/*
  Author: Tomas M <tomas@slax.org>
  License: GNU GPL

  A dynamically allocated virtual disk with automatic session snapshots and named history.
*/

#define _GNU_SOURCE 1
#define FUSE_USE_VERSION 31

#include <fuse.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statfs.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "storage.h"
#include "crypt.h"
#include "format.h"
#include "durable.h"
#include "freeze.h"
#include "report.h"

static struct storage *disk;
static const char *disk_path="/virtual.dat";
static const char *snapshot_path="/snapshot";
static const char *snapshots_path="/snapshots";
static const char *stats_path="/stats";
static const char *history_path="/snapshots.json";
static const char *encryption_path="/encryption";
static char virtual_path[PATH_MAX];
static int virtual_directory=-1;
static pthread_mutex_t snapshot_commands=PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t conversion_mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t conversion_wake=PTHREAD_COND_INITIALIZER;
static pthread_t conversion_worker;
static int conversion_started, conversion_stop, conversion_requested;
#define PASSWORD_MAX 1024
#define FUSE_FILESYSTEM_MAGIC 0x65735546
struct name_list { char *bytes; size_t length; };

// Yield between batches and sleep when there is no conversion to work on.
static void *convert_background(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&conversion_mutex);
    while (!conversion_stop)
    {
        conversion_requested=0;
        pthread_mutex_unlock(&conversion_mutex);
        int result=storage_convert_encryption(disk);
        pthread_mutex_lock(&conversion_mutex);
        if (conversion_stop || conversion_requested) continue;
        if (!result) pthread_cond_wait(&conversion_wake, &conversion_mutex);
        else
        {
            struct timespec deadline;
            clock_gettime(CLOCK_REALTIME, &deadline);
            if (result<0) deadline.tv_sec++;
            else
            {
                deadline.tv_nsec+=2000000;
                if (deadline.tv_nsec>=1000000000) { deadline.tv_nsec-=1000000000; deadline.tv_sec++; }
            }
            pthread_cond_timedwait(&conversion_wake, &conversion_mutex, &deadline);
        }
    }
    pthread_mutex_unlock(&conversion_mutex);
    return NULL;
}

// Exact IDs are shared by startup, protection and immutable image paths.
static uint64_t parse_id(const char *text)
{
    if (strlen(text)!=16 || strspn(text, "0123456789abcdef")!=16) return 0;
    return strtoull(text, NULL, 16);
}

// Image identities never change when their human-readable names are edited.
static uint64_t snapshot_id(const char *path)
{
    if (strncmp(path, "/snapshots/", 11) || strlen(path+11)!=20 || strcmp(path+27, ".dat")) return 0;
    char id[17]; memcpy(id, path+11, 16); id[16]=0;
    return parse_id(id);
}

// Text handles keep one complete report while other requests change live state.
static int text_file(const char *path)
{
    return !strcmp(path, snapshot_path) || !strcmp(path, stats_path) || !strcmp(path, history_path);
}

// Share one JSON schema between offline inspection and mounted read-only reports.
static int text_content(const char *path, char **bytes)
{
    if (!strcmp(path, snapshot_path)) return storage_snapshot_list(disk, 0, bytes);
    if (!strcmp(path, history_path)) return storage_snapshot_report(disk, 1, bytes);
    if (!strcmp(path, snapshots_path)) return storage_snapshot_list(disk, 1, bytes);
    struct storage_info info;
    int result=storage_get_info(disk, &info);
    return result ? result : storage_info_report(&info, 1, bytes);
}

// Freeze each listing for one open handle so large reads and readdir offsets agree.
static int open_text(const char *path, struct fuse_file_info *fi)
{
    struct name_list *list=calloc(1, sizeof(*list));
    if (!list) return -ENOMEM;
    int result=text_content(path, &list->bytes);
    if (result < 0) { free(list); return result; }
    list->length=result;
    fi->fh=(uintptr_t)list;
    return 0;
}

// Expose the working disk, live controls and immutable saved images.
static int dynfilefs_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    memset(st, 0, sizeof(*st));
    uint64_t id=snapshot_id(path);
    if (!strcmp(path, "/") || !strcmp(path, snapshots_path))
    {
        st->st_mode=S_IFDIR|0755;
        if (!strcmp(path, snapshots_path)) st->st_mode=S_IFDIR|0555;
        st->st_nlink=2;
    }
    else if (!strcmp(path, disk_path))
    {
        st->st_mode=S_IFREG|0444;
        st->st_nlink=1;
        st->st_size=storage_size(disk);
    }
    else if (!strcmp(path, encryption_path))
    {
        st->st_mode=S_IFREG|0200; st->st_nlink=1; st->st_uid=getuid(); st->st_gid=getgid();
    }
    else if (text_file(path))
    {
        st->st_mode=S_IFREG|0400;
        if (!strcmp(path, snapshot_path)) st->st_mode=S_IFREG|0600;
        st->st_nlink=1;
        if (fi && fi->fh) st->st_size=((struct name_list *)(uintptr_t)fi->fh)->length;
        else
        {
            char *bytes;
            int result=text_content(path, &bytes);
            if (result < 0) return result;
            st->st_size=result;
            free(bytes);
        }
        st->st_uid=getuid();
        st->st_gid=getgid();
    }
    else if (id)
    {
        uint64_t size;
        int result=storage_snapshot_stat(disk, id, &size);
        if (result) return result;
        st->st_mode=S_IFREG|0444;
        st->st_nlink=1;
        st->st_size=size;
    }
    else return -ENOENT;
    return 0;
}

// Pin a directory listing without holding snapshot images open.
static int dynfilefs_opendir(const char *path, struct fuse_file_info *fi)
{
    if (!strcmp(path, "/")) return 0;
    return strcmp(path, snapshots_path) ? -ENOENT : open_text(snapshots_path, fi);
}

// Use resumable offsets for directories containing many stable image IDs.
static int dynfilefs_readdir(const char *path, void *buffer, fuse_fill_dir_t fill, off_t offset, struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    if (offset < 0) return -EINVAL;
    if (strcmp(path, "/") && strcmp(path, snapshots_path)) return -ENOENT;
    const char *entries[]={".", "..", disk_path+1, snapshot_path+1, snapshots_path+1, stats_path+1, history_path+1, encryption_path+1};
    size_t count=!strcmp(path, "/") ? sizeof(entries)/sizeof(*entries) : 2;
    for (size_t i=0; i < count; i++)
        if ((off_t)i >= offset && fill(buffer, entries[i], NULL, i+1, 0)) return 0;
    if (!strcmp(path, "/")) return 0;
    struct name_list *list=(struct name_list *)(uintptr_t)fi->fh;
    off_t position=2;
    for (char *start=list->bytes; start && *start;)
    {
        char *end=strchr(start, '\n'), name[NAME_MAX+1];
        size_t length=end ? (size_t)(end-start) : strlen(start);
        if (length+4 > NAME_MAX) return -EIO;
        memcpy(name, start, length);
        memcpy(name+length, ".dat", 5);
        if (position >= offset && fill(buffer, name, NULL, position+1, 0)) return 0;
        position++;
        start=end ? end+1 : NULL;
    }
    return 0;
}

// Pin saved mappings until release and reject every writable snapshot open.
static int dynfilefs_open(const char *path, struct fuse_file_info *fi)
{
    if (!strcmp(path, disk_path)) return 0;
    if (!strcmp(path, encryption_path))
    {
        if (fuse_get_context()->uid!=getuid() || (fi->flags&O_ACCMODE)!=O_WRONLY) return -EACCES;
        fi->direct_io=1;
        return 0;
    }
    if (text_file(path))
    {
        int writable=(fi->flags&O_ACCMODE)!=O_RDONLY || (fi->flags&O_TRUNC);
        if (strcmp(path, snapshot_path) && writable) return -EROFS;
        fi->direct_io=1;
        return (fi->flags&O_ACCMODE)==O_WRONLY ? 0 : open_text(path, fi);
    }
    uint64_t id=snapshot_id(path);
    if (id)
    {
        if ((fi->flags&O_ACCMODE)!=O_RDONLY || (fi->flags&O_TRUNC)) return -EROFS;
        struct storage_snapshot *view;
        int result=storage_snapshot_open(disk, id, &view);
        if (result) return result;
        fi->fh=(uintptr_t)view;
        fi->direct_io=1;
        return 0;
    }
    return -ENOENT;
}

// Drop directory/control buffers or the reference protecting a saved image.
static int dynfilefs_release(const char *path, struct fuse_file_info *fi)
{
    if (!fi->fh) return 0;
    if (text_file(path) || !strcmp(path, snapshots_path))
    {
        struct name_list *list=(struct name_list *)(uintptr_t)fi->fh;
        free(list->bytes);
        free(list);
    }
    else storage_snapshot_close(disk, (struct storage_snapshot *)(uintptr_t)fi->fh);
    fi->fh=0;
    return 0;
}

// Start conversion after FUSE has daemonized, keeping I/O buffers owned by FUSE.
static void *dynfilefs_init(struct fuse_conn_info *connection, struct fuse_config *config)
{
    connection->max_read=1024*1024;
    if (connection->max_write > 1024*1024) connection->max_write=1024*1024;
    config->entry_timeout=0;
    config->attr_timeout=0;
    int error=pthread_create(&conversion_worker, NULL, convert_background, NULL);
    if (error) fprintf(stderr, "Cannot start conversion worker: %s\n", strerror(error));
    else conversion_started=1;
    return NULL;
}

// Route immutable reads through their pinned mapping and controls through text.
static int dynfilefs_read(const char *path, char *buffer, size_t size, off_t offset, struct fuse_file_info *fi)
{
    if (!strcmp(path, disk_path)) return storage_read(disk, buffer, size, offset);
    if (offset < 0) return -EINVAL;
    if (text_file(path))
    {
        struct name_list *list=(struct name_list *)(uintptr_t)fi->fh;
        if ((uint64_t)offset >= list->length) return 0;
        if (size > list->length-offset) size=list->length-offset;
        memcpy(buffer, list->bytes+offset, size);
        return size;
    }
    uint64_t id=snapshot_id(path);
    if (id) return storage_snapshot_read(disk, (struct storage_snapshot *)(uintptr_t)fi->fh, buffer, size, offset);
    return -ENOENT;
}

// Persist complete control commands while leaving FUSE workers available to freeze I/O.
static int dynfilefs_write(const char *path, const char *buffer, size_t size, off_t offset, struct fuse_file_info *fi)
{
    if (!strcmp(path, disk_path)) return storage_write(disk, buffer, size, offset);
    if (!strcmp(path, encryption_path))
    {
        if (fuse_get_context()->uid!=getuid()) return -EACCES;
        if (offset || size<2 || size>2*PASSWORD_MAX+2 || memchr(buffer, '\n', size)) return -EINVAL;
        if (!conversion_started) return -EAGAIN;
        char fields[2*PASSWORD_MAX+2];
        memcpy(fields, buffer+1, size-1); fields[size-1]=0;
        size_t first=strlen(fields);
        int result=-EINVAL;
        if (first && first<=PASSWORD_MAX)
        {
            if (buffer[0]=='D' && size==first+1) result=storage_decrypt(disk, fields);
            if (buffer[0]=='E' && size==first+1) result=storage_encrypt(disk, fields);
            // A change contains current and new passphrases separated by exactly one NUL.
            if (buffer[0]=='P' && size>first+2)
            {
                char *next=fields+first+1;
                size_t second=strlen(next);
                if (second<=PASSWORD_MAX && size==first+second+2)
                    result=storage_change_password(disk, fields, next);
            }
        }
        sodium_memzero(fields, sizeof(fields));
        if (!result)
        {
            pthread_mutex_lock(&conversion_mutex);
            conversion_requested=1;
            pthread_cond_signal(&conversion_wake);
            pthread_mutex_unlock(&conversion_mutex);
        }
        return result ? result : (int)size;
    }
    if (!strcmp(path, snapshot_path))
    {
        if (!size) return 0;
        if (offset || size > DYN_NAME_MAX+25 || memchr(buffer, 0, size)) return -EINVAL;
        char command[DYN_NAME_MAX+26];
        memcpy(command, buffer, size);
        command[size]=0;
        if (command[size-1]=='\n') command[size-1]=0;
        int create=!strncmp(command, "create ", 7), protect=!strncmp(command, "protect ", 8);
        int autosnapshot=!strcmp(command, "autosnapshot on") || !strcmp(command, "autosnapshot off");
        int rename=!strncmp(command, "rename ", 7);
        const char *identity=NULL;
        if (protect) identity=command+8;
        else if (!strncmp(command, "unprotect ", 10)) identity=command+10;
        uint64_t id=identity ? parse_id(identity) : 0;
        if (identity && !id) return -EINVAL;
        if (rename)
        {
            if (strlen(command) < 24 || command[23]!=' ') return -EINVAL;
            command[23]=0; id=parse_id(command+7);
            if (!id) return -EINVAL;
        }
        int known=identity || create || autosnapshot || rename;
        if (!known && strncmp(command, "delete ", 7)) return -EINVAL;
        if (pthread_mutex_trylock(&snapshot_commands)) return -EBUSY;
        int result;
        if (rename) result=storage_snapshot_rename(disk, id, command+24);
        else if (identity) result=storage_snapshot_protect(disk, id, protect);
        else if (autosnapshot) result=storage_set_autosnapshot(disk, !strcmp(command, "autosnapshot on"));
        else if (create)
        {
            struct filesystem_freeze *state=NULL;
            result=filesystem_freeze(virtual_directory, virtual_path, &state);
            if (!result)
            {
                result=storage_snapshot_create(disk, command+7);
                int thaw=filesystem_thaw(state);
                if (thaw) fprintf(stderr, "Cannot thaw snapshot filesystem: %s\n", strerror(-thaw));
                if (!result) result=thaw;
            }
        }
        else result=storage_snapshot_delete(disk, command+7);
        pthread_mutex_unlock(&snapshot_commands);
        return result ? result : (int)size;
    }
    uint64_t id=snapshot_id(path);
    if (text_file(path) || id) return -EROFS;
    return -ENOENT;
}

// Synchronization preserves the latest recoverable working state.
static int dynfilefs_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    if (!strcmp(path, disk_path)) return storage_sync(disk);
    uint64_t id=snapshot_id(path);
    return text_file(path) || id || !strcmp(path, encryption_path) ? 0 : -ENOENT;
}

// Keep sizes fixed; shell redirection must not change a control before its write.
static int dynfilefs_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    if (!strcmp(path, disk_path)) return 0;
    uint64_t id=snapshot_id(path);
    if (!strcmp(path, snapshot_path) || !strcmp(path, encryption_path)) return size ? -EINVAL : 0;
    return text_file(path) || id ? -EROFS : -ENOENT;
}

// Preserve the virtual file's existing no-op permission-change behavior.
static int dynfilefs_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    uint64_t id=snapshot_id(path);
    if (!strcmp(path, disk_path) || !strcmp(path, snapshot_path)) return 0;
    return text_file(path) || id ? -EROFS : -ENOENT;
}

// Ownership belongs to the mount rather than individual storage blocks.
static int dynfilefs_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{
    uint64_t id=snapshot_id(path);
    if (!strcmp(path, disk_path) || !strcmp(path, snapshot_path)) return 0;
    return text_file(path) || id ? -EROFS : -ENOENT;
}

static const struct fuse_operations operations={
    .init=dynfilefs_init,
    .getattr=dynfilefs_getattr,
    .opendir=dynfilefs_opendir,
    .readdir=dynfilefs_readdir,
    .releasedir=dynfilefs_release,
    .open=dynfilefs_open,
    .release=dynfilefs_release,
    .read=dynfilefs_read,
    .write=dynfilefs_write,
    .fsync=dynfilefs_fsync,
    .truncate=dynfilefs_truncate,
    .chmod=dynfilefs_chmod,
    .chown=dynfilefs_chown,
};

// Keep command help aligned with the physical split limit and session semantics.
static void usage(const char *program)
{
    printf("DynFileFS 6.05 (storage formats %d and %d)\n\n", DYN_FORMAT, CRYPT_FORMAT);
    printf("usage: %s -f storage_file -m mount_dir [-s size_MiB] [-p split_MiB] [-d] [--restore NAME] [--protect ID]\n", program);
    printf("       %s -o size=size_MiB,split=split_MiB storage_file mount_dir\n", program);
    printf("       %s -f storage_file --info|--snapshots [--json]\n", program);
    printf("       %s --encrypt|--decrypt|--change-password mount_dir [--password-fd FD]\n", program);
    printf("\n");
    printf("  -f, --file PATH       Storage metadata file; data parts use .0, .1, ...\n");
    printf("  -m, --mountdir PATH   Empty mount directory for virtual.dat and snapshot controls.\n");
    printf("  -s, --size MiB        Virtual size; +MiB grows existing storage by a delta.\n");
    printf("                       Smaller sizes are ignored; a new disk needs a size.\n");
    printf("  -p, --split MiB       Maximum physical part size, including indexes; default 4088 MiB.\n");
    printf("  -d                   Stay in the foreground and enable FUSE debugging.\n");
    printf("  -i, --info           Inspect geometry and reusableBytes without mounting or changes.\n");
    printf("  --snapshots          Show the saved history tree, including deleted ancestors.\n");
    printf("  --json               Return --info or --snapshots as JSON.\n");
    printf("  --tsv                Return --snapshots as ordered menu rows with compact tree lanes.\n");
    printf("  --hide ID:NAME       Collapse this exact point in --tsv output; repeat for more points.\n");
    printf("  --restore NAME       Start from a saved point; also available as -o restore=NAME.\n");
    printf("  --protect ID         Retain an exact snapshot ID throughout this mount; repeat for more IDs.\n");
    printf("  --no-auto-snapshots  Mount without automatic startup or clean-end snapshots.\n");
    printf("  --password-fd FD     Read one passphrase, or current and new on separate lines for a change.\n");
    printf("  --encrypt DIR        Encrypt the mounted store in place in the background.\n");
    printf("  --decrypt DIR        Decrypt the mounted store in place in the background.\n");
    printf("  --change-password DIR  Replace the passphrase on a mounted encrypted store.\n");
    printf("\nFormat-500 storage converts automatically on its first mount.\n");
    printf("By default each session starts at a saved point; a changed clean unmount creates a new one.\n");
    printf("The latest ten automatic points are retained; manually named points stay until deleted.\n");
    printf("After interruption, the last successful fsync is recovered.\n");
    printf("Read mount_dir/snapshot to list saved names; write 'create NAME', 'delete NAME', 'protect ID' or 'unprotect ID'.\n");
    printf("Write 'rename ID NAME' to rename a point while keeping its identity and saved content.\n");
    printf("Use --auto-snapshot-limit N (or -o auto_snapshot_limit=N); 0 keeps all automatic points (default).\n");
    printf("Write 'autosnapshot off' or 'autosnapshot on' to control automatic clean-end points for this mount.\n");
    printf("Creation freezes a detected direct loop-mounted ext4/XFS filesystem automatically.\n");
    printf("Saved images are read-only files at mount_dir/snapshots/ID.dat, using stable IDs from snapshots.json.\n");
    printf("Read stats and snapshots.json for live JSON capacity and history reports.\n");
    printf("An open saved image cannot be deleted; reusable blocks are consumed before growing parts.\n");
}

static volatile sig_atomic_t password_signal;

// Let the prompt restore echo before forwarding an interruption to the caller.
static void interrupt_password(int signal)
{
    password_signal=signal;
}

// Read one bounded passphrase without using argv, the environment or terminal echo.
static int read_password(int fd, const char *prompt, char password[PASSWORD_MAX+1])
{
    struct termios saved;
    const int signals[]={SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP};
    struct sigaction previous[sizeof(signals)/sizeof(*signals)], action={.sa_handler=interrupt_password};
    size_t installed=0;
    int terminal=fd<0, result=0, echo_disabled=0;
    if (terminal)
    {
        fd=open("/dev/tty", O_RDWR|O_CLOEXEC);
        if (fd<0) return -errno;
        if (tcgetattr(fd, &saved)) { result=-errno; close(fd); return result; }
        password_signal=0;
        sigemptyset(&action.sa_mask);
        while (installed<sizeof(signals)/sizeof(*signals))
        {
            if (sigaction(signals[installed], &action, &previous[installed])) { result=-errno; break; }
            installed++;
        }
        struct termios hidden=saved; hidden.c_lflag&=~ECHO;
        if (!result && tcsetattr(fd, TCSAFLUSH, &hidden)) result=-errno;
        else if (!result) echo_disabled=1;
        if (!result && write(fd, prompt, strlen(prompt))<0) result=-errno;
    }
    size_t size=0;
    while (!result && (!terminal || !password_signal))
    {
        ssize_t count=read(fd, password+size, 1);
        if (count<0 && errno==EINTR) continue;
        if (count<0) { result=-errno; break; }
        if (!count || password[size]=='\n') break;
        if (!password[size] || size==PASSWORD_MAX) { result=-EINVAL; break; }
        size++;
    }
    password[size]=0;
    if (echo_disabled)
    {
        if (tcsetattr(fd, TCSAFLUSH, &saved) && !result) result=-errno;
        if (write(fd, "\n", 1)<0 && !result) result=-errno;
    }
    // FUSE redirects standard streams when daemonizing. Keep these slots occupied
    // so a backing directory or journal cannot take their place before fuse_main.
    if (!terminal && fd<=STDERR_FILENO)
    {
        int empty=open("/dev/null", O_RDWR|O_CLOEXEC);
        if ((empty<0 || dup2(empty, fd)<0) && !result) result=-errno;
        if (empty>=0) close(empty);
    }
    else close(fd);
    for (size_t i=0; i<installed; i++) sigaction(signals[i], &previous[i], NULL);
    if (terminal && password_signal)
    {
        sodium_memzero(password, PASSWORD_MAX+1);
        return -EINTR;
    }
    return result;
}

// Send one command to the owner-only FUSE control file.
static int encryption_command(int action, const char *mount, int password_fd)
{
    char command[2*PASSWORD_MAX+3]={(char)action}, path[PATH_MAX];
    int error=storage_name(path, mount, encryption_path), fd=-1;
    if (!error)
    {
        fd=open(path, O_WRONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        struct statfs fs;
        struct stat st;
        if (fd<0 || fstatfs(fd, &fs) || fstat(fd, &st)) error=-errno;
        else
        {
            int control=st.st_mode==(S_IFREG|0200) && !st.st_size && st.st_uid==getuid();
            if (fs.f_type!=FUSE_FILESYSTEM_MAGIC || !control) error=-ENODEV;
        }
    }
    char *passphrase=command+1;
    int first_fd=password_fd;
    // read_password closes its descriptor; retain the second line for a change.
    if (!error && action=='P' && password_fd>=0 && (first_fd=dup(password_fd))<0) error=-errno;
    if (!error) error=read_password(first_fd, action=='E' ? "New passphrase: " : "Current passphrase: ", passphrase);
    if (!error && !*passphrase) error=-ENOKEY;
    if (!error && action=='P')
    {
        passphrase+=strlen(passphrase)+1;
        error=read_password(password_fd, "New passphrase: ", passphrase);
        if (!error && !*passphrase) error=-ENOKEY;
    }
    if (!error && action!='D' && password_fd<0)
    {
        char confirmation[PASSWORD_MAX+1];
        error=read_password(-1, "Confirm passphrase: ", confirmation);
        if (!error && strcmp(passphrase, confirmation)) error=-EINVAL;
        sodium_memzero(confirmation, sizeof(confirmation));
    }
    if (!error)
    {
        size_t length=(size_t)(passphrase-command)+strlen(passphrase);
        ssize_t count=write(fd, command, length);
        if (count<0) error=-errno;
        else if ((size_t)count!=length) error=-EIO;
    }
    if (fd>=0) close(fd);
    sodium_memzero(command, sizeof(command));
    if (error==-ENOKEY) fprintf(stderr, "A nonempty passphrase is required.\n");
    else if (error==-EACCES && action!='E' && fd>=0) fprintf(stderr, "Incorrect current password.\n");
    else if (error) fprintf(stderr, "Encryption command failed: %s\n", strerror(-error));
    return !!error;
}

// Parse MiB without allowing overflow of the signed file-offset range.
static uint64_t parse_size(const char *value)
{
    char *end;
    errno=0;
    long long size=strtoll(value, &end, 10);
    int invalid=errno || end==value || *end;
    if (invalid || size < 0 || size > LLONG_MAX/1024/1024)
    {
        fprintf(stderr, "Invalid size in MiB: %s\n", value);
        exit(1);
    }
    return (uint64_t)size*1024*1024;
}

// Accept an exact nonnegative count; zero retains every automatic point.
static size_t parse_automatic_limit(const char *value)
{
    char *end; errno=0;
    unsigned long long count=strtoull(value, &end, 10);
    if (errno || !*value || strspn(value, "0123456789")!=strlen(value) || *end || count>SIZE_MAX)
    {
        fprintf(stderr, "Invalid automatic snapshot limit: %s\n", value); exit(1);
    }
    return (size_t)count;
}

// Repeated startup protections cover an existing selection and an independently requested view.
static void add_protection(const char *text, uint64_t **ids, size_t *count)
{
    uint64_t id=parse_id(text);
    if (!id) { fprintf(stderr, "--protect requires a nonzero 16-digit lowercase hexadecimal ID.\n"); exit(1); }
    if (*count==SIZE_MAX/sizeof(**ids)) { fprintf(stderr, "Too many protected snapshots.\n"); exit(1); }
    uint64_t *grown=realloc(*ids, (*count+1)*sizeof(**ids));
    if (!grown) { perror("Cannot protect snapshot"); exit(1); }
    *ids=grown; grown[(*count)++]=id;
}

// Parse mount and fstab options.
int main(int argc, char **argv)
{
    if (argc>1 && !strcmp(argv[1], "--metadata")) return durable_command(argc, argv);
    const char *file="", *mount="", *restore=NULL, *conversion_mount=NULL;
    uint64_t *protected_ids=NULL;
    size_t protected_count=0, automatic_limit=0;
    const char **hidden=NULL;
    size_t hidden_count=0;
    uint64_t size=0, increase=0, split=0;
    int debug=0, info=0, snapshots=0, json=0, tsv=0, automatic=1, mount_options=0, option;
    int password_fd=-1, action=0;
    static const struct option options[]={
        {"options", required_argument, NULL, 'o'},
        {"file", required_argument, NULL, 'f'},
        {"mountdir", required_argument, NULL, 'm'},
        {"size", required_argument, NULL, 's'},
        {"split", required_argument, NULL, 'p'},
        {"debug", no_argument, NULL, 'd'},
        {"info", no_argument, NULL, 'i'},
        {"snapshots", no_argument, NULL, 'S'},
        {"json", no_argument, NULL, 'j'},
        {"tsv", no_argument, NULL, 'T'},
        {"hide", required_argument, NULL, 'H'},
        {"restore", required_argument, NULL, 'r'},
        {"protect", required_argument, NULL, 'P'},
        {"auto-snapshot-limit", required_argument, NULL, 'L'},
        {"no-auto-snapshots", no_argument, NULL, 'A'},
        {"password-fd", required_argument, NULL, 'K'},
        {"encrypt", required_argument, NULL, 'E'},
        {"decrypt", required_argument, NULL, 'D'},
        {"change-password", required_argument, NULL, 'C'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    while ((option=getopt_long(argc, argv, "f:m:s:p:o:r:P:dih", options, NULL)) != -1)
    {
        if (strchr("mspodrPAL", option)) mount_options=1;
        switch (option)
        {
            case 'f': file=optarg; break;
            case 'm': mount=optarg; break;
            case 's': size=parse_size(optarg); increase=optarg[0]=='+' ? size : 0; break;
            case 'p': split=parse_size(optarg); break;
            case 'd': debug=1; break;
            case 'i': info=1; break;
            case 'S': snapshots=1; break;
            case 'j': json=1; break;
            case 'T': tsv=1; break;
            case 'H':
            {
                char id[17]; snprintf(id, sizeof(id), "%.16s", optarg);
                int valid=strlen(optarg)>17 && optarg[16]==':' && parse_id(id);
                if (!valid) { fprintf(stderr, "--hide requires ID:NAME with a nonzero 16-digit lowercase hexadecimal ID.\n"); return 1; }
                if (hidden_count==SIZE_MAX/sizeof(*hidden)) { fprintf(stderr, "Too many hidden snapshots.\n"); return 1; }
                const char **grown=realloc(hidden, (hidden_count+1)*sizeof(*hidden));
                if (!grown) { perror("Cannot filter snapshots"); return 1; }
                hidden=grown; hidden[hidden_count++]=optarg;
                break;
            }
            case 'r': restore=optarg; break;
            case 'P': add_protection(optarg, &protected_ids, &protected_count); break;
            case 'A': automatic=0; break;
            case 'L': automatic_limit=parse_automatic_limit(optarg); break;
            case 'K':
            {
                char *end;
                errno=0;
                long fd=strtol(optarg, &end, 10);
                int parsed=!errno && end!=optarg && !*end;
                int valid_fd=fd>=0 && fd<=INT_MAX;
                if (!parsed || !valid_fd || password_fd>=0)
                { fprintf(stderr, "Invalid password descriptor.\n"); return 1; }
                password_fd=(int)fd;
                break;
            }
            case 'E': case 'D': case 'C':
                if (action) { fprintf(stderr, "Specify one encryption command.\n"); return 1; }
                action=option=='C' ? 'P' : option; conversion_mount=optarg;
                break;
            case 'h': usage(argv[0]); return 0;
            case 'o':
            {
                char *next;
                for (char *value=strtok_r(optarg, ",", &next); value; value=strtok_r(NULL, ",", &next))
                {
                    if (!strncmp(value, "size=", 5))
                    {
                        size=parse_size(value+5);
                        increase=value[5]=='+' ? size : 0;
                    }
                    else if (!strncmp(value, "auto_snapshot_limit=", 20)) automatic_limit=parse_automatic_limit(value+20);
                    else if (!strncmp(value, "split=", 6)) split=parse_size(value+6);
                    else if (!strncmp(value, "restore=", 8)) restore=value+8;
                    else if (!strncmp(value, "protect=", 8)) add_protection(value+8, &protected_ids, &protected_count);
                }
                break;
            }
            default: fprintf(stderr, "Try '%s --help' for usage.\n", argv[0]); return 1;
        }
    }
    if (action)
    {
        int report=info || snapshots || json;
        int unexpected_options=mount_options || report || tsv || hidden_count;
        int unexpected_arguments=*file || optind!=argc;
        if (unexpected_options || unexpected_arguments)
        { fprintf(stderr, "An encryption command takes a mount directory and an optional passphrase descriptor.\n"); return 1; }
        return encryption_command(action, conversion_mount, password_fd);
    }
    if (!*file && optind < argc) file=argv[optind++];
    if ((tsv && (!snapshots || json)) || (hidden_count && !tsv))
    { fprintf(stderr, "--tsv requires --snapshots without --json; --hide requires --tsv.\n"); return 1; }
    if (info || snapshots)
    {
        int invalid_path=!*file || *mount || optind!=argc;
        if (invalid_path || mount_options || (info && snapshots))
        {
            fprintf(stderr, "Usage: %s -f storage_file --info|--snapshots [--json|--tsv] (without mount options)\n", argv[0]);
            return 1;
        }
        char password[PASSWORD_MAX+1], *report=NULL;
        const char *secret=NULL;
        int result=0;
        if (password_fd>=0)
        {
            result=read_password(password_fd, NULL, password);
            secret=password;
        }
        while (!result)
        {
            if (info)
            {
                struct storage_info saved;
                result=storage_inspect_password(file, &saved, secret);
                if (!result) result=storage_info_report(&saved, json, &report);
            }
            else
            {
                enum snapshot_format format=tsv ? SNAPSHOT_TSV : (json ? SNAPSHOT_JSON : SNAPSHOT_TEXT);
                result=storage_snapshot_inspect_password(file, format, hidden, hidden_count, &report, secret);
            }
            if (result!=-ENOKEY || secret) break;
            result=read_password(-1, "Passphrase: ", password);
            secret=password;
        }
        sodium_memzero(password, sizeof(password));
        free(hidden);
        if (result < 0)
        {
            if (result==-EBUSY) fprintf(stderr, "Storage is mounted; read stats or snapshots.json in its mount directory.\n");
            else fprintf(stderr, "Cannot inspect storage: %s\n", strerror(-result));
            return 1;
        }
        int failed=fwrite(report, 1, result, stdout)!=(size_t)result;
        free(report);
        return fflush(stdout)==EOF || failed;
    }
    if (json) { fprintf(stderr, "--json requires --info or --snapshots.\n"); return 1; }
    if (!*mount && optind < argc) mount=argv[optind++];
    if (!*file || !*mount || optind != argc) { usage(argv[0]); return 1; }
    if (restore && !*restore) { fprintf(stderr, "A named snapshot is required for --restore.\n"); return 1; }
    char *directory=realpath(mount, NULL);
    if (!directory) { fprintf(stderr, "Cannot resolve mount directory: %s\n", strerror(errno)); return 1; }
    // Pin the parent, not the FUSE root itself: an owned mount handle would prevent unmount.
    char *name=NULL;
    int error=storage_path(directory, &virtual_directory, &name);
    free(directory);
    if (error) { fprintf(stderr, "Cannot open mount parent: %s\n", strerror(-error)); return 1; }
    int length=snprintf(virtual_path, sizeof(virtual_path), "%s%s", name, disk_path);
    free(name);
    if (length >= (int)sizeof(virtual_path)) { close(virtual_directory); fprintf(stderr, "Mount directory is too long.\n"); return 1; }
    char password[PASSWORD_MAX+1];
    const char *secret=NULL;
    if (password_fd>=0)
    {
        error=read_password(password_fd, NULL, password);
        secret=password;
    }
    while (!error)
    {
        error=storage_open_password(&disk, file, size, increase, split, restore, protected_ids, protected_count,
                                    automatic, automatic_limit, secret);
        if (error!=-ENOKEY || secret) break;
        error=read_password(-1, "Passphrase: ", password);
        secret=password;
    }
    sodium_memzero(password, sizeof(password));
    free(protected_ids);
    if (error)
    {
        fprintf(stderr, "Cannot open storage: %s\n", strerror(-error));
        close(virtual_directory);
        return 1;
    }

    // Retain systemd's shutdown exemption until the mounted filesystem is unmounted.
    argv[0][0]='@';
    char *fuse_args[]={argv[0], (char *)mount, "-o", "max_read=1048576", debug ? "-d" : NULL, NULL};
    int result=fuse_main(debug ? 5 : 4, fuse_args, &operations, NULL);
    if (conversion_started)
    {
        pthread_mutex_lock(&conversion_mutex);
        conversion_stop=1;
        pthread_cond_signal(&conversion_wake);
        pthread_mutex_unlock(&conversion_mutex);
        pthread_join(conversion_worker, NULL);
    }
    // Signal and loop-error exits also destroy FUSE, but must not commit the session.
    if (!result)
    {
        int finish_error=storage_finish(disk);
        if (finish_error) fprintf(stderr, "Cannot finish storage: %s\n", strerror(-finish_error));
        result=!!finish_error;
    }
    close(virtual_directory);
    storage_close(disk);
    return result;
}
