#define _GNU_SOURCE
#include "crypt.h"
#include "durable.h"
#include "format.h"
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <sodium.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAGE DYN_BLOCK_SIZE
#define KEY_BYTES 32
#define NONCE_BYTES 24
#define TAG_BYTES 16
#define KEY_OPS 3
#define KEY_MEMORY (64U*1024*1024)
#define KEY_SUFFIX ".crypt.key"
#define PLAN_SUFFIX ".crypt.plan"
#define REDO_SUFFIX ".crypt.redo"
#define TAG_CACHE_SIZE 16

struct key_record
{
    char magic[8];
    uint64_t generation, checksum, mode, done, ops, memory;
    unsigned char salt[crypto_pwhash_SALTBYTES], nonce[NONCE_BYTES], wrapped[KEY_BYTES+TAG_BYTES], mac[crypto_auth_BYTES];
};
struct key_page
{
    struct key_record key;
    unsigned char padding[PAGE-sizeof(struct key_record)];
};
struct sealed_record
{
    char magic[8];
    uint64_t length;
    unsigned char nonce[NONCE_BYTES], tag[TAG_BYTES];
};
struct record_ad
{
    char suffix[64];
    uint64_t length, position;
};
struct block_tag { unsigned char nonce[NONCE_BYTES], tag[TAG_BYTES]; };
struct tag_file { size_t part; int fd; };
struct redo_header
{
    char magic[8];
    uint64_t mode, done, part, slot, count;
    unsigned char mac[crypto_auth_BYTES];
};
struct redo_record
{
    struct redo_header header;
    unsigned char padding[PAGE-sizeof(struct redo_header)];
    struct block_tag tags[CRYPT_BATCH_SLOTS];
    unsigned char data[CRYPT_BATCH_SLOTS*PAGE];
};
struct conversion_run
{
    uint64_t slot;
    size_t part, count;
    unsigned char plain[];
};
struct seal_run
{
    size_t part, count;
    uint64_t slot;
    struct block_tag *tags;
    unsigned char *dest;
    const unsigned char *source;
};
struct crypt_job { const struct seal_run *run; int fd, error; };
struct store_crypt
{
    int directory, redo, error, directory_dirty;
    unsigned status;
    const char *path;
    pthread_rwlock_t io;
    pthread_mutex_t tag_lock;
    size_t tag_count;
    long tag_fd_limit;
    struct tag_file tag_files[TAG_CACHE_SIZE];
    pthread_mutex_t job_lock;
    sem_t job_ready, job_done;
    pthread_t worker;
    int parallel, worker_started;
    struct crypt_job *job;
    const struct conversion_run *active;
    struct key_page current;
    uint64_t total, *parts;
    size_t part_count;
    unsigned char master[KEY_BYTES], data_key[KEY_BYTES], meta_key[KEY_BYTES], auth_key[KEY_BYTES], plain_key[KEY_BYTES];
};

_Static_assert(sizeof(struct sealed_record)==CRYPT_RECORD_OVERHEAD, "sealed record size");
_Static_assert(sizeof(struct key_page)==PAGE && sizeof(struct block_tag)==40, "on-disk record sizes");

// Keep file sizes and bounds independent of untrusted crypto metadata.
static int file_length(int fd, uint64_t *length)
{
    struct stat st;
    if (fstat(fd, &st)) return -errno;
    if (!S_ISREG(st.st_mode) || st.st_size<0) return -EIO;
    *length=(uint64_t)st.st_size;
    return 0;
}

// Reserve disk space before publishing an in-place conversion on filesystems such as FAT.
static int reserve_file(int fd, uint64_t length)
{
    uint64_t position=0;
    int result=file_length(fd, &position);
    if (result || position>=length) return result;
    int error=posix_fallocate(fd, (off_t)position, (off_t)(length-position));
    if (error && error!=EOPNOTSUPP && error!=ENOSYS && error!=EINVAL) return -error;
    static const unsigned char zeros[64*1024];
    for (; error && position<length; position+=sizeof(zeros))
    {
        size_t count=length-position<sizeof(zeros) ? (size_t)(length-position) : sizeof(zeros);
        result=write_at(fd, zeros, count, (off_t)position);
        if (result) return result;
    }
    return fsync(fd) ? -errno : 0;
}

// Use distinct subkeys for payloads, serialized metadata and disk bookkeeping.
static void derive_keys(struct store_crypt *crypt)
{
    crypto_kdf_derive_from_key(crypt->data_key, KEY_BYTES, 1, "DYNFSkey", crypt->master);
    crypto_kdf_derive_from_key(crypt->meta_key, KEY_BYTES, 2, "DYNFSkey", crypt->master);
    crypto_kdf_derive_from_key(crypt->auth_key, KEY_BYTES, 3, "DYNFSkey", crypt->master);
    crypto_kdf_derive_from_key(crypt->plain_key, KEY_BYTES, 4, "DYNFSkey", crypt->master);
}

// Allocate one key context with a borrowed pinned directory and backing basename.
static struct store_crypt *new_crypt(int directory, const char *path)
{
    struct store_crypt *crypt=calloc(1, sizeof(*crypt));
    if (!crypt) return NULL;
    crypt->directory=directory; crypt->path=path; crypt->redo=-1;
    pthread_rwlock_init(&crypt->io, NULL);
    pthread_mutex_init(&crypt->tag_lock, NULL);
    crypt->tag_fd_limit=sysconf(_SC_OPEN_MAX)-TAG_CACHE_SIZE;
    pthread_mutex_init(&crypt->job_lock, NULL);
    if (sysconf(_SC_NPROCESSORS_ONLN)>1 && !sem_init(&crypt->job_ready, 0, 0))
    {
        if (!sem_init(&crypt->job_done, 0, 0)) crypt->parallel=1;
        else sem_destroy(&crypt->job_ready);
    }
    return crypt;
}

// Release the key context without touching a store's published state.
void crypt_close(struct store_crypt *crypt)
{
    if (!crypt) return;
    if (crypt->worker_started)
    {
        crypt->job=NULL;
        sem_post(&crypt->job_ready);
        pthread_join(crypt->worker, NULL);
    }
    if (crypt->parallel) { sem_destroy(&crypt->job_ready); sem_destroy(&crypt->job_done); }
    pthread_mutex_destroy(&crypt->job_lock);
    for (size_t i=0; i<crypt->tag_count; i++) close(crypt->tag_files[i].fd);
    pthread_mutex_destroy(&crypt->tag_lock);
    if (crypt->redo>=0) close(crypt->redo);
    pthread_rwlock_destroy(&crypt->io);
    free(crypt->parts);
    sodium_memzero(crypt, sizeof(*crypt));
    free(crypt);
}

// Fail closed for this process when a persistent write may have partially committed.
int crypt_stop(struct store_crypt *crypt, int error)
{
    if (error) __atomic_store_n(&crypt->error, error, __ATOMIC_RELAXED);
    return error;
}

// A pending redo must be recovered before this process can use the disk again.
int crypt_error(const struct store_crypt *crypt)
{
    return crypt ? __atomic_load_n(&crypt->error, __ATOMIC_RELAXED) : 0;
}

// Only the authoritative key page selects the mount's encryption mode.
enum storage_encryption crypt_mode(const struct store_crypt *crypt)
{
    return crypt ? (enum storage_encryption)(__atomic_load_n(&crypt->status, __ATOMIC_RELAXED)>>8) : STORAGE_PLAIN;
}

// Report durable work in either direction, reserving 100% for completion.
unsigned crypt_percent(const struct store_crypt *crypt)
{
    return crypt ? __atomic_load_n(&crypt->status, __ATOMIC_RELAXED)&255 : 0;
}

// Publish a consistent progress value without waiting for any disk operation.
static void report_key(struct store_crypt *crypt)
{
    unsigned mode=(unsigned)le64toh(crypt->current.key.mode);
    double done=crypt->total ? (double)le64toh(crypt->current.key.done)*100.0/(double)crypt->total : 0;
    unsigned percent=mode==STORAGE_ENCRYPTED ? 100 : (done>=100 ? 99 : (unsigned)done);
    __atomic_store_n(&crypt->status, (mode<<8)|percent, __ATOMIC_RELAXED);
}

// Recognize the format marker before relying on any key or encoded length.
int crypt_is_sealed(const void *bytes, size_t length)
{
    return length>=8 && !memcmp(bytes, "DYNFS602", 8);
}

// Bind encrypted metadata to its file and, for the log, its byte position.
int crypt_seal(const struct store_crypt *crypt, const char *suffix, uint64_t position,
               const void *plain, size_t length, unsigned char **bytes)
{
    if (length>SIZE_MAX-sizeof(struct sealed_record)) return -EOVERFLOW;
    struct sealed_record *record=malloc(sizeof(*record)+length);
    if (!record) return -ENOMEM;
    memcpy(record->magic, "DYNFS602", 8);
    record->length=htole64(length);
    struct record_ad ad={.length=record->length, .position=htole64(position)};
    strcpy(ad.suffix, suffix);
    randombytes_buf(record->nonce, sizeof(record->nonce));
    crypto_aead_xchacha20poly1305_ietf_encrypt_detached((unsigned char *)(record+1), record->tag, NULL,
        plain, length, (const unsigned char *)&ad, sizeof(ad), NULL, record->nonce, crypt->meta_key);
    *bytes=(unsigned char *)record;
    return 0;
}

// Authenticate before any snapshot or journal parser may consume the plaintext.
int crypt_unseal(const struct store_crypt *crypt, const char *suffix, uint64_t position,
                 unsigned char *bytes, size_t available, unsigned char **plain, size_t *length)
{
    if (available<sizeof(struct sealed_record) || !crypt_is_sealed(bytes, available)) return -EIO;
    struct sealed_record header;
    memcpy(&header, bytes, sizeof(header));
    uint64_t size=le64toh(header.length);
    if (size>available-sizeof(header)) return -EIO;
    unsigned char *payload=bytes+sizeof(header);
    struct record_ad ad={.length=header.length, .position=htole64(position)};
    strcpy(ad.suffix, suffix);
    // A corrupt length must not let a failed decryption overwrite a later journal record.
    if (crypto_aead_xchacha20poly1305_ietf_decrypt_detached(NULL, NULL, payload, size, header.tag,
        (const unsigned char *)&ad, sizeof(ad), header.nonce, crypt->meta_key)) return -EBADMSG;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt_detached(payload, NULL, payload, size, header.tag,
        (const unsigned char *)&ad, sizeof(ad), header.nonce, crypt->meta_key)) return -EBADMSG;
    *plain=payload; *length=(size_t)size;
    return 0;
}

// The checksum finds a complete page before password verification chooses a key.
static int valid_key_page(struct key_page *page)
{
    if (memcmp(page->key.magic, "DYNKEY02", 8) || !page->key.generation) return 0;
    uint64_t saved=page->key.checksum;
    page->key.checksum=0;
    int valid=metadata_checksum((unsigned char *)page, sizeof(*page))==le64toh(saved);
    page->key.checksum=saved;
    return valid;
}

// Bound Argon2id costs before using parameters read from removable media.
static int password_key(const struct key_record *record, const char *password, unsigned char *key)
{
    uint64_t ops=le64toh(record->ops), memory=le64toh(record->memory);
    if (ops<KEY_OPS || ops>16 || memory<KEY_MEMORY || memory>256U*1024*1024) return -EIO;
    return crypto_pwhash(key, KEY_BYTES, password, strlen(password), record->salt, ops,
                        (size_t)memory, crypto_pwhash_ALG_ARGON2ID13) ? -ENOMEM : 0;
}

// Authenticate the passphrase against the current wrapper without storing the passphrase.
static int unwrap_key(const struct key_record *record, const char *password, unsigned char *master)
{
    if (!password || !*password) return -EACCES;
    unsigned char key[KEY_BYTES];
    int result=password_key(record, password, key);
    if (!result && crypto_aead_xchacha20poly1305_ietf_decrypt(master, NULL, NULL, record->wrapped, sizeof(record->wrapped),
        (const unsigned char *)&record->ops, sizeof(record->ops)+sizeof(record->memory)+sizeof(record->salt),
        record->nonce, key)) result=-EACCES;
    sodium_memzero(key, sizeof(key));
    return result;
}

// Verify the mounted key before allowing a password change or decryption.
int crypt_verify_password(const struct store_crypt *crypt, const char *password)
{
    unsigned char master[KEY_BYTES];
    int result=unwrap_key(&crypt->current.key, password, master);
    if (!result && sodium_memcmp(master, crypt->master, sizeof(master))) result=-EACCES;
    sodium_memzero(master, sizeof(master));
    return result;
}

// Authenticate the password wrapper separately from the mutable conversion fields.
static int wrap_key(struct store_crypt *crypt, struct key_record *record, const char *password)
{
    if (!password || !*password) return -EINVAL;
    record->ops=htole64(KEY_OPS); record->memory=htole64(KEY_MEMORY);
    randombytes_buf(record->salt, sizeof(record->salt));
    randombytes_buf(record->nonce, sizeof(record->nonce));
    unsigned char key[KEY_BYTES];
    int result=password_key(record, password, key);
    if (!result && crypto_aead_xchacha20poly1305_ietf_encrypt(record->wrapped, NULL, crypt->master, KEY_BYTES,
        (const unsigned char *)&record->ops, sizeof(record->ops)+sizeof(record->memory)+sizeof(record->salt),
        NULL, record->nonce, key)) result=-EIO;
    sodium_memzero(key, sizeof(key));
    return result;
}

// Store a fresh page before retiring any previous password wrapper.
static int save_key(struct store_crypt *crypt, struct key_page *next, int retire)
{
    uint64_t generation=le64toh(crypt->current.key.generation);
    if (generation==UINT64_MAX) return -EOVERFLOW;
    next->key.generation=htole64(generation+1);
    next->key.checksum=0;
    crypto_auth(next->key.mac, (const unsigned char *)&next->key, offsetof(struct key_record, mac), crypt->auth_key);
    next->key.checksum=htole64(metadata_checksum((const unsigned char *)next, sizeof(*next)));
    int fd=open_suffix(crypt->directory, crypt->path, KEY_SUFFIX, O_RDWR);
    if (fd<0) return fd;
    off_t position=((generation+1)%2)*PAGE;
    int result=write_at(fd, next, sizeof(*next), position);
    if (!result && fsync(fd)) result=-errno;
    if (!result)
    {
        pthread_rwlock_wrlock(&crypt->io);
        crypt->current=*next;
        report_key(crypt);
        pthread_rwlock_unlock(&crypt->io);
        if (retire)
        {
            static const unsigned char zero[PAGE];
            result=write_at(fd, zero, sizeof(zero), PAGE-position);
            if (!result && fsync(fd)) result=-errno;
        }
    }
    close(fd);
    return crypt_stop(crypt, result);
}

// Load the immutable list of physical extents captured at conversion start.
static int load_plan(struct store_crypt *crypt)
{
    int fd=open_suffix(crypt->directory, crypt->path, PLAN_SUFFIX, O_RDONLY);
    if (fd<0) return fd;
    uint64_t length=0;
    int result=file_length(fd, &length);
    if (!result && (length<CRYPT_RECORD_OVERHEAD || length>CRYPT_RECORD_OVERHEAD+DYN_MAX_PARTS*8)) result=-EIO;
    unsigned char *bytes=result ? NULL : malloc((size_t)length);
    if (!result && !bytes) result=-ENOMEM;
    if (!result) result=read_at(fd, bytes, (size_t)length, 0);
    close(fd);
    unsigned char *plain=NULL; size_t size=0;
    if (!result) result=crypt_unseal(crypt, PLAN_SUFFIX, 0, bytes, (size_t)length, &plain, &size);
    if (!result && size%8) result=-EIO;
    if (!result && size)
    {
        crypt->parts=malloc(size);
        if (!crypt->parts) result=-ENOMEM;
    }
    for (size_t i=0; !result && i<size/8; i++)
    {
        uint64_t count;
        memcpy(&count, plain+i*8, 8);
        count=le64toh(count);
        if (count>UINT64_MAX-crypt->total) result=-EIO;
        else crypt->parts[i]=crypt->total+=count;
    }
    if (!result && le64toh(crypt->current.key.done)>crypt->total) result=-EIO;
    crypt->part_count=size/8;
    free(bytes);
    return result;
}

// Select the latest complete key page before attempting the supplied password.
int crypt_open(struct store_crypt **result, int directory, const char *path, const char *password)
{
    *result=NULL;
    if (!password) return -ENOKEY;
    if (!*password) return -EACCES;
    if (sodium_init()<0) return -EIO;
    int fd=open_suffix(directory, path, KEY_SUFFIX, O_RDONLY);
    if (fd<0) return fd;
    struct key_page pages[2];
    int error=read_at(fd, pages, sizeof(pages), 0);
    close(fd);
    if (error) return error;
    int first=valid_key_page(&pages[0]), second=valid_key_page(&pages[1]);
    if (!first && !second) return -EIO;
    if (first && second && pages[0].key.generation==pages[1].key.generation) return -EIO;
    size_t index=!first || (second && le64toh(pages[1].key.generation)>le64toh(pages[0].key.generation));
    struct key_record *record=&pages[index].key;
    struct store_crypt *crypt=new_crypt(directory, path);
    if (!crypt) return -ENOMEM;
    error=unwrap_key(record, password, crypt->master);
    if (!error)
    {
        derive_keys(crypt);
        crypt->current=pages[index];
        record->checksum=0;
        if (crypto_auth_verify(record->mac, (const unsigned char *)record, offsetof(struct key_record, mac), crypt->auth_key)) error=-EIO;
        uint64_t mode=le64toh(record->mode);
        if (!error && (mode<STORAGE_ENCRYPTING || mode>STORAGE_DECRYPTING)) error=-EIO;
        if (!error && mode==STORAGE_ENCRYPTED && record->done) error=-EIO;
        if (!error && mode!=STORAGE_ENCRYPTED) error=load_plan(crypt);
        if (!error) report_key(crypt);
    }
    if (error) crypt_close(crypt);
    else *result=crypt;
    return error;
}

// Reserve the journal and key pages while the original plaintext format is authoritative.
int crypt_create(struct store_crypt **result, int directory, const char *path, const char *password)
{
    *result=NULL;
    if (!password || !*password) return -EINVAL;
    if (sodium_init()<0) return -EIO;
    struct store_crypt *crypt=new_crypt(directory, path);
    if (!crypt) return -ENOMEM;
    randombytes_buf(crypt->master, sizeof(crypt->master));
    derive_keys(crypt);
    memcpy(crypt->current.key.magic, "DYNKEY02", 8);
    int error=wrap_key(crypt, &crypt->current.key, password);
    if (!error)
    {
        int fd=open_suffix(directory, path, KEY_SUFFIX, O_RDWR|O_CREAT|O_TRUNC);
        error=fd<0 ? fd : reserve_file(fd, 2*PAGE);
        if (fd>=0) close(fd);
    }
    if (!error)
    {
        int fd=open_suffix(directory, path, REDO_SUFFIX, O_RDWR|O_CREAT|O_TRUNC);
        error=fd<0 ? fd : reserve_file(fd, sizeof(struct redo_record));
        if (fd>=0) crypt->redo=fd;
    }
    if (!error) error=sync_directory(directory, path);
    if (error) crypt_close(crypt);
    else *result=crypt;
    return error;
}

// An authenticated new wrapper opens the same data key on the next mount.
int crypt_password(struct store_crypt *crypt, const char *password)
{
    struct key_page next=crypt->current;
    int result=wrap_key(crypt, &next.key, password);
    return result ? result : save_key(crypt, &next, 1);
}

// The new direction becomes authoritative only after its extent list is durable.
int crypt_begin(struct store_crypt *crypt, enum storage_encryption mode, const uint64_t *parts, size_t count)
{
    uint64_t *limits=count ? malloc(count*8) : NULL, total=0;
    if (count && !limits) return -ENOMEM;
    for (size_t i=0; i<count; i++)
    {
        if (parts[i]>UINT64_MAX-total) { free(limits); return -EOVERFLOW; }
        limits[i]=htole64(parts[i]); total+=parts[i];
    }
    unsigned char *bytes=NULL;
    int result=crypt_seal(crypt, PLAN_SUFFIX, 0, limits, count*8, &bytes);
    if (!result)
    {
        int fd=open_suffix(crypt->directory, crypt->path, PLAN_SUFFIX, O_RDWR|O_CREAT);
        result=fd<0 ? fd : write_at(fd, bytes, count*8+CRYPT_RECORD_OVERHEAD, 0);
        if (!result && fsync(fd)) result=-errno;
        if (fd>=0) close(fd);
    }
    free(bytes);
    if (!result) result=crypt_sync_directory(crypt, 1);
    struct key_page next=crypt->current;
    next.key.mode=htole64(mode); next.key.done=0;
    if (!result)
    {
        free(crypt->parts);
        uint64_t end=0;
        for (size_t i=0; i<count; i++) limits[i]=end+=parts[i];
        crypt->parts=limits; limits=NULL;
        crypt->part_count=count; crypt->total=total;
        result=save_key(crypt, &next, 0);
    }
    free(limits);
    return result;
}

// Derive the next physical position from the count without including split gaps.
size_t crypt_next(struct store_crypt *crypt, size_t *part, uint64_t *slot)
{
    uint64_t done=le64toh(crypt->current.key.done), start=0;
    for (size_t i=0; i<crypt->part_count; i++)
    {
        if (done<crypt->parts[i])
        {
            *part=i; *slot=done-start;
            uint64_t remaining=crypt->parts[i]-done;
            return remaining<CRYPT_BATCH_SLOTS ? (size_t)remaining : CRYPT_BATCH_SLOTS;
        }
        start=crypt->parts[i];
    }
    return 0;
}

// Publish work only after the data and its tag page have reached disk.
static int advance_conversion(struct store_crypt *crypt, size_t count)
{
    struct key_page next=crypt->current;
    next.key.done=htole64(le64toh(next.key.done)+count);
    return save_key(crypt, &next, 0);
}

// A fully encrypted mount requires authentication for every referenced slot.
int crypt_complete(struct store_crypt *crypt)
{
    struct key_page next=crypt->current;
    next.key.mode=htole64(STORAGE_ENCRYPTED); next.key.done=0;
    int result=save_key(crypt, &next, 0);
    if (!result) { free(crypt->parts); crypt->parts=NULL; crypt->part_count=0; crypt->total=0; }
    return result;
}

// A numbered part has the same offsets in both modes; its compact tag plane is separate.
static int open_tag_file(struct store_crypt *crypt, size_t part, int flags)
{
    char suffix[32];
    snprintf(suffix, sizeof(suffix), ".%zu.tags", part);
    int fd=open_suffix(crypt->directory, crypt->path, suffix, flags & ~O_CREAT);
    if (fd!=-ENOENT || !(flags&O_CREAT)) return fd;
    fd=open_suffix(crypt->directory, crypt->path, suffix, flags|O_EXCL);
    if (fd>=0) __atomic_store_n(&crypt->directory_dirty, 1, __ATOMIC_RELAXED);
    return fd==-EEXIST ? open_suffix(crypt->directory, crypt->path, suffix, flags & ~O_CREAT) : fd;
}

// Keep recent writable files open: FAT's flush option waits on the last writable close.
static int open_tags(struct store_crypt *crypt, size_t part, int flags)
{
    pthread_mutex_lock(&crypt->tag_lock);
    struct tag_file *files=crypt->tag_files;
    size_t i=0;
    while (i<crypt->tag_count && files[i].part!=part) i++;
    if (i<crypt->tag_count)
    {
        struct tag_file hit=files[i];
        int fd=fcntl(hit.fd, F_DUPFD_CLOEXEC, 0);
        if (fd>=0 && fd<crypt->tag_fd_limit)
        {
            memmove(files+1, files, i*sizeof(*files));
            files[0]=hit;
        }
        else
        {
            // Return the retained descriptor to leave room for data files and checkpoints.
            if (fd>=0) close(fd);
            crypt->tag_count--;
            memmove(files+i, files+i+1, (crypt->tag_count-i)*sizeof(*files));
            fd=hit.fd;
        }
        pthread_mutex_unlock(&crypt->tag_lock);
        return fd;
    }
    int fd=open_tag_file(crypt, part, flags), evicted=-1;
    if (crypt->tag_count && (fd>=crypt->tag_fd_limit || fd==-EMFILE))
        evicted=files[--crypt->tag_count].fd;
    else if (fd>=0 && fd<crypt->tag_fd_limit && flags!=O_RDONLY)
    {
        int keep=fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (keep>=0)
        {
            if (i==TAG_CACHE_SIZE) evicted=files[--i].fd;
            else crypt->tag_count++;
            memmove(files+1, files, i*sizeof(*files));
            files[0]=(struct tag_file){.part=part, .fd=keep};
        }
    }
    pthread_mutex_unlock(&crypt->tag_lock);
    // Other requests can use their own descriptors while FAT releases an evicted part.
    if (evicted>=0 && close(evicted))
    {
        int error=-errno;
        if (fd>=0) close(fd);
        return error;
    }
    if (fd==-EMFILE && evicted>=0) return open_tag_file(crypt, part, flags);
    return fd;
}

// Preflight the small amount of extra space needed before publishing the new format.
int crypt_prepare_part(struct store_crypt *crypt, size_t part, uint64_t blocks)
{
    int fd=open_tags(crypt, part, O_RDWR|O_CREAT);
    if (fd<0) return fd;
    int result=reserve_file(fd, blocks*sizeof(struct block_tag));
    if (close(fd) && !result) result=-errno;
    return result;
}

// Persist tag names together with the existing data-part directory changes.
int crypt_sync_directory(struct store_crypt *crypt, int dirty)
{
    if (!dirty && !__atomic_load_n(&crypt->directory_dirty, __ATOMIC_RELAXED)) return 0;
    int result=sync_directory(crypt->directory, crypt->path);
    if (!result) __atomic_store_n(&crypt->directory_dirty, 0, __ATOMIC_RELAXED);
    return result;
}

// Older partial data blocks and unallocated tags have an implicit zero-filled tail.
static int read_extent(int fd, void *bytes, size_t size, off_t position)
{
    while (size && fd>=0)
    {
        ssize_t count=pread(fd, bytes, size, position);
        if (count<0 && errno==EINTR) continue;
        if (count<0) return -errno;
        if (!count) break;
        bytes=(unsigned char *)bytes+count; size-=count; position+=count;
    }
    memset(bytes, 0, size);
    return 0;
}

// Plaintext produced during decryption still has an authenticated physical address.
static void sign_plain(const struct store_crypt *crypt, unsigned char *tag, const uint64_t *ad,
                       const unsigned char *bytes)
{
    crypto_generichash_state state;
    crypto_generichash_init(&state, crypt->plain_key, KEY_BYTES, TAG_BYTES);
    crypto_generichash_update(&state, (const unsigned char *)ad, 2*sizeof(uint64_t));
    crypto_generichash_update(&state, bytes, PAGE);
    crypto_generichash_final(&state, tag, TAG_BYTES);
}

// Only unconverted slots of the original plaintext extent may lack a tag.
static int decode_block(struct store_crypt *crypt, size_t part, uint64_t slot,
                        const struct block_tag *tag, unsigned char *bytes)
{
    uint64_t ad[]={htole64(part), htole64(slot)};
    if (!sodium_is_zero(tag->nonce, sizeof(tag->nonce)))
        return crypto_aead_xchacha20poly1305_ietf_decrypt_detached(bytes, NULL, bytes, PAGE, tag->tag,
            (const unsigned char *)ad, sizeof(ad), tag->nonce, crypt->data_key) ? -EBADMSG : 0;
    enum storage_encryption mode=crypt_mode(crypt);
    if (mode==STORAGE_DECRYPTING)
    {
        unsigned char expected[TAG_BYTES];
        sign_plain(crypt, expected, ad, bytes);
        return sodium_memcmp(expected, tag->tag, sizeof(expected)) ? -EBADMSG : 0;
    }
    if (mode!=STORAGE_ENCRYPTING || part>=crypt->part_count || !sodium_is_zero(tag->tag, sizeof(tag->tag))) return -EBADMSG;
    uint64_t start=part ? crypt->parts[part-1] : 0;
    if (slot>=crypt->parts[part]-start || start+slot<le64toh(crypt->current.key.done)) return -EBADMSG;
    return 0;
}

// Seal independent blocks into the output buffer with their original physical addresses.
static void seal_blocks(const struct store_crypt *crypt, const struct seal_run *run, size_t first, size_t end)
{
    for (size_t i=first; i<end; i++)
    {
        uint64_t ad[]={htole64(run->part), htole64(run->slot+i)};
        struct block_tag *tag=&run->tags[i];
        // An all-zero nonce denotes a plaintext slot during conversion.
        while (sodium_is_zero(tag->nonce, sizeof(tag->nonce))) randombytes_buf(tag->nonce, sizeof(tag->nonce));
        crypto_aead_xchacha20poly1305_ietf_encrypt_detached(run->dest+i*PAGE, tag->tag, NULL, run->source+i*PAGE, PAGE,
            (const unsigned char *)ad, sizeof(ad), NULL, tag->nonce, crypt->data_key);
    }
}

// A signal may interrupt a Linux semaphore wait before the job has changed hands.
static void wait_job(sem_t *signal)
{
    while (sem_wait(signal) && errno==EINTR) {}
}

// Seal the upper half of a run or flush the tag file alongside its data file.
static void *crypt_worker(void *arg)
{
    struct store_crypt *crypt=arg;
    for (;;)
    {
        wait_job(&crypt->job_ready);
        struct crypt_job *job=crypt->job;
        if (!job) return NULL;
        if (job->run) seal_blocks(crypt, job->run, job->run->count/2, job->run->count);
        else job->error=fsync(job->fd) ? -errno : 0;
        sem_post(&crypt->job_done);
    }
}

// A busy helper or an unavailable thread always falls back to the caller.
static int start_job(struct store_crypt *crypt, struct crypt_job *job)
{
    if (!crypt->parallel || pthread_mutex_trylock(&crypt->job_lock)) return 0;
    if (!crypt->worker_started) crypt->worker_started=!pthread_create(&crypt->worker, NULL, crypt_worker, crypt);
    if (!crypt->worker_started) { pthread_mutex_unlock(&crypt->job_lock); return 0; }
    crypt->job=job;
    sem_post(&crypt->job_ready);
    return 1;
}

// Keep the job and its buffers alive until the helper has returned its result.
static void finish_job(struct store_crypt *crypt)
{
    wait_job(&crypt->job_done);
    crypt->job=NULL;
    pthread_mutex_unlock(&crypt->job_lock);
}

// The mapping checkpoint can follow only after both independent files have reached disk.
int crypt_sync_part(struct store_crypt *crypt, size_t part, int data_fd)
{
    int tags=open_tags(crypt, part, O_RDWR);
    if (tags<0 && tags!=-ENOENT) return tags;
    struct crypt_job job={.fd=tags};
    int parallel=tags>=0 && start_job(crypt, &job);
    int result=fsync(data_fd) ? -errno : 0;
    if (parallel)
    {
        finish_job(crypt);
        if (!result) result=job.error;
    }
    else if (!result && tags>=0 && fsync(tags)) result=-errno;
    if (tags>=0 && close(tags) && !result) result=-errno;
    return result;
}

// Small requests and concurrent writers proceed immediately on their own FUSE thread.
static void encode_run(struct store_crypt *crypt, size_t part, uint64_t slot, struct block_tag *tags,
                       unsigned char *dest, const unsigned char *source, size_t count)
{
    if (crypt_mode(crypt)==STORAGE_DECRYPTING)
    {
        memcpy(dest, source, count*PAGE);
        memset(tags, 0, count*sizeof(*tags));
        for (size_t i=0; i<count; i++)
        {
            uint64_t ad[]={htole64(part), htole64(slot+i)};
            sign_plain(crypt, tags[i].tag, ad, source+i*PAGE);
        }
        return;
    }
    randombytes_buf(tags, count*sizeof(*tags));
    struct seal_run run={.part=part, .count=count, .slot=slot, .tags=tags, .dest=dest, .source=source};
    struct crypt_job job={.run=&run};
    if (count>=32 && start_job(crypt, &job))
    {
        seal_blocks(crypt, &run, 0, count/2);
        finish_job(crypt);
    }
    else seal_blocks(crypt, &run, 0, count);
}

// Read each plane once per physical run, then verify every visible block.
static int read_run(struct store_crypt *crypt, int fd, int tags, size_t part, uint64_t slot,
                    unsigned char *bytes, size_t count, const unsigned char *live)
{
    struct block_tag checks[CRYPT_BATCH_SLOTS];
    int result=read_extent(fd, bytes, count*PAGE, (off_t)(slot*PAGE));
    if (!result) result=read_extent(tags, checks, count*sizeof(*checks), (off_t)(slot*sizeof(*checks)));
    for (size_t i=0; !result && i<count; i++)
    {
        if (!live || live[i]) result=decode_block(crypt, part, slot+i, &checks[i], bytes+i*PAGE);
        else memset(bytes+i*PAGE, 0, PAGE);
    }
    return result;
}

// Readers use immutable plaintext for the one range being rewritten, including during fsync.
int crypt_read(struct store_crypt *crypt, int fd, size_t part, uint64_t slot, void *bytes, size_t length, size_t offset)
{
    pthread_rwlock_rdlock(&crypt->io);
    int result=crypt_error(crypt), tags=-1, opened=0;
    unsigned char edge[PAGE];
    const struct conversion_run *active=crypt->active;
    while (!result && length)
    {
        int partial=offset || length<PAGE;
        size_t count=partial ? 1 : length/PAGE;
        if (count>CRYPT_BATCH_SLOTS) count=CRYPT_BATCH_SLOTS;
        int from_memory=0;
        if (active && part==active->part)
        {
            if (slot<active->slot && count>active->slot-slot) count=(size_t)(active->slot-slot);
            if (slot>=active->slot && slot-active->slot<active->count)
            {
                from_memory=1;
                size_t remaining=active->count-(size_t)(slot-active->slot);
                if (count>remaining) count=remaining;
            }
        }
        size_t size=count*PAGE-offset;
        if (size>length) size=length;
        if (from_memory) memcpy(bytes, active->plain+(slot-active->slot)*PAGE+offset, size);
        else
        {
            if (!opened)
            {
                tags=open_tags(crypt, part, O_RDONLY);
                if (tags<0 && tags!=-ENOENT) result=tags;
                opened=1;
            }
            if (!result) result=read_run(crypt, fd, tags, part, slot, partial ? edge : bytes, count, NULL);
            if (!result && partial) memcpy(bytes, edge+offset, size);
        }
        bytes=(unsigned char *)bytes+size; length-=size; offset=0; slot+=count;
    }
    if (tags>=0) close(tags);
    pthread_rwlock_unlock(&crypt->io);
    return result;
}

// Write a private COW range. A later fsync publishes its mapping and both planes.
int crypt_write(struct store_crypt *crypt, int fd, size_t part, uint64_t slot, const void *bytes, size_t count)
{
    int result=crypt_error(crypt);
    if (result) return result;
    if (!count || count>CRYPT_BATCH_SLOTS) return -EINVAL;
    int tags=open_tags(crypt, part, O_RDWR|O_CREAT);
    if (tags<0) return tags;
    struct block_tag checks[CRYPT_BATCH_SLOTS];
    unsigned char *encoded=malloc(count*PAGE);
    if (!encoded) { close(tags); return -ENOMEM; }
    encode_run(crypt, part, slot, checks, encoded, bytes, count);
    result=write_at(fd, encoded, count*PAGE, (off_t)(slot*PAGE));
    if (!result) result=write_at(tags, checks, count*sizeof(*checks), (off_t)(slot*sizeof(*checks)));
    free(encoded);
    if (close(tags) && !result) result=-errno;
    return result;
}

// Only in-place conversion needs after-images; its progress record supersedes the last redo.
static int apply_redo(const struct redo_record *record, int data_fd, int tags_fd)
{
    uint64_t slot=le64toh(record->header.slot), count=le64toh(record->header.count);
    int result=write_at(data_fd, record->data, (size_t)count*PAGE, (off_t)(slot*PAGE));
    if (!result) result=write_at(tags_fd, record->tags, (size_t)count*sizeof(*record->tags),
                                 (off_t)(slot*sizeof(*record->tags)));
    if (!result && (fsync(data_fd) || fsync(tags_fd))) result=-errno;
    return result;
}

// Finish the latest in-place run before loading any mapping or data from disk.
static int recover_run(struct store_crypt *crypt, int fd)
{
    struct redo_header header;
    int result=read_at(fd, &header, sizeof(header), 0);
    if (result || memcmp(header.magic, "DYNRED02", 8)) return result;
    if (header.mode!=crypt->current.key.mode || le64toh(header.done)<le64toh(crypt->current.key.done)) return 0;
    uint64_t count=le64toh(header.count);
    if (!count || count>CRYPT_BATCH_SLOTS) return 0;
    size_t length=offsetof(struct redo_record, data)+(size_t)count*PAGE;
    struct redo_record *record=malloc(length);
    if (!record) return -ENOMEM;
    result=read_at(fd, record, length, 0);
    unsigned char mac[crypto_auth_BYTES];
    if (!result)
    {
        memcpy(mac, record->header.mac, sizeof(mac));
        memset(record->header.mac, 0, sizeof(mac));
        if (crypto_auth_verify(mac, (const unsigned char *)record, length, crypt->auth_key))
        { free(record); return 0; }
        size_t part; uint64_t slot;
        size_t expected=crypt_next(crypt, &part, &slot);
        if (header.done!=crypt->current.key.done || count!=expected) result=-EIO;
        else if (le64toh(header.part)!=part || le64toh(header.slot)!=slot) result=-EIO;
        else
        {
            char suffix[32]; snprintf(suffix, sizeof(suffix), ".%zu", part);
            int data=open_suffix(crypt->directory, crypt->path, suffix, O_RDWR);
            int tags=data<0 ? data : open_tags(crypt, part, O_RDWR);
            result=tags<0 ? tags : apply_redo(record, data, tags);
            if (!result) result=advance_conversion(crypt, expected);
            if (tags>=0) close(tags);
            if (data>=0) close(data);
        }
    }
    free(record);
    return result;
}

// Retire an interrupted password replacement without discarding same-password progress pages.
static int retire_wrapper(struct store_crypt *crypt)
{
    int fd=open_suffix(crypt->directory, crypt->path, KEY_SUFFIX, O_RDWR);
    if (fd<0) return fd;
    struct key_page old;
    off_t position=(1-le64toh(crypt->current.key.generation)%2)*PAGE;
    int result=read_at(fd, &old, sizeof(old), position);
    size_t wrapper=offsetof(struct key_record, mac)-offsetof(struct key_record, ops);
    if (!result && !sodium_is_zero((const unsigned char *)&old, sizeof(old)) &&
        memcmp(&old.key.ops, &crypt->current.key.ops, wrapper))
    {
        static const unsigned char zeros[PAGE];
        result=write_at(fd, zeros, sizeof(zeros), position);
        if (!result && fsync(fd)) result=-errno;
    }
    close(fd);
    return result;
}

// Verify the conversion geometry and replay only an authenticated, still-uncommitted range.
int crypt_recover(struct store_crypt *crypt, uint64_t capacity)
{
    uint64_t start=0;
    for (size_t i=0; i<crypt->part_count; i++)
    {
        if (crypt->parts[i]-start>capacity) return -EIO;
        start=crypt->parts[i];
    }
    int fd=open_suffix(crypt->directory, crypt->path, REDO_SUFFIX, O_RDWR);
    if (fd<0) return fd;
    crypt->redo=fd;
    int result=recover_run(crypt, fd);
    return result ? result : retire_wrapper(crypt);
}

// The allocator pins this range while readers can continue through its plaintext overlay.
int crypt_convert(struct store_crypt *crypt, int fd, size_t part, uint64_t slot, size_t count, const unsigned char *live)
{
    int tags=open_tags(crypt, part, O_RDWR);
    if (tags<0) return tags;
    size_t length=offsetof(struct redo_record, data)+count*PAGE;
    struct redo_record *record=calloc(1, length);
    struct conversion_run *run=malloc(sizeof(*run)+count*PAGE);
    int result=!record || !run ? -ENOMEM : 0;
    if (!result)
    {
        run->part=part; run->slot=slot; run->count=count;
        pthread_rwlock_rdlock(&crypt->io);
        result=read_run(crypt, fd, tags, part, slot, run->plain, count, live);
        pthread_rwlock_unlock(&crypt->io);
    }
    if (!result)
    {
        encode_run(crypt, part, slot, record->tags, record->data, run->plain, count);
        memcpy(record->header.magic, "DYNRED02", 8);
        record->header.mode=crypt->current.key.mode; record->header.done=crypt->current.key.done;
        record->header.part=htole64(part); record->header.slot=htole64(slot); record->header.count=htole64(count);
        unsigned char mac[crypto_auth_BYTES];
        crypto_auth(mac, (const unsigned char *)record, length, crypt->auth_key);
        memcpy(record->header.mac, mac, sizeof(mac));
        result=write_at(crypt->redo, record, length, 0);
        if (!result && fsync(crypt->redo)) result=-errno;
        if (result) crypt_stop(crypt, result);
        if (!result)
        {
            pthread_rwlock_wrlock(&crypt->io);
            crypt->active=run;
            pthread_rwlock_unlock(&crypt->io);
            result=apply_redo(record, fd, tags);
            if (!result) result=advance_conversion(crypt, count);
            crypt_stop(crypt, result);
            pthread_rwlock_wrlock(&crypt->io);
            crypt->active=NULL;
            pthread_rwlock_unlock(&crypt->io);
        }
    }
    free(run); free(record);
    close(tags);
    return result;
}

// Remove crypto companions only after the authoritative main record is plaintext.
int crypt_remove(int directory, const char *path, size_t parts)
{
    int fd=open_suffix(directory, path, KEY_SUFFIX, O_RDWR);
    if (fd==-ENOENT)
    {
        int redo=open_suffix(directory, path, REDO_SUFFIX, O_RDONLY);
        if (redo<0) return redo==-ENOENT ? 0 : redo;
        close(redo);
    }
    static const unsigned char zeros[2*PAGE];
    int result=fd==-ENOENT ? 0 : fd;
    if (fd>=0)
    {
        uint64_t length=0;
        result=file_length(fd, &length);
        size_t wipe=length<sizeof(zeros) ? (size_t)length : sizeof(zeros);
        if (!result && wipe) result=write_at(fd, zeros, wipe, 0);
        if (!result && fsync(fd)) result=-errno;
        close(fd);
    }
    for (size_t i=0; !result && i<parts; i++)
    {
        char suffix[32], name[PATH_MAX];
        snprintf(suffix, sizeof(suffix), ".%zu.tags", i);
        result=storage_name(name, path, suffix);
        if (!result) result=durable_unlink(directory, name);
    }
    const char *suffixes[]={PLAN_SUFFIX, KEY_SUFFIX, REDO_SUFFIX};
    for (size_t i=0; !result && i<sizeof(suffixes)/sizeof(*suffixes); i++)
    {
        char name[PATH_MAX];
        result=storage_name(name, path, suffixes[i]);
        if (!result) result=durable_unlink(directory, name);
    }
    return result;
}
