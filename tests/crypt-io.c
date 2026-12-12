#define _GNU_SOURCE
#include "../storage.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <time.h>
#include <unistd.h>

int __real_fsync(int fd);
ssize_t __real_pwrite(int fd, const void *bytes, size_t count, off_t offset);
ssize_t __real_pwrite64(int fd, const void *bytes, size_t count, off_t offset);

static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake=PTHREAD_COND_INITIALIZER;
static int paused, release_run;
static int fail_sync;
static _Thread_local int converting, fail_tag, flushes, count_tags, tag_writes;

// Identify only files belonging to the current process's disposable backing store.
static int part_file(int fd, const char *suffix)
{
    char link[48], path[4096];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t size=readlink(link, path, sizeof(path));
    size_t tail=strlen(suffix);
    return size>=(ssize_t)tail && !memcmp(path+size-tail, suffix, tail);
}

// Hold the converter until a foreground read and write have both returned.
static void stall(void)
{
    pthread_mutex_lock(&gate);
    if (!release_run)
    {
        paused=1;
        pthread_cond_signal(&wake);
        while (!release_run) pthread_cond_wait(&wake, &gate);
    }
    pthread_mutex_unlock(&gate);
}

// Conversion syncs one raw file; ordinary buffered writes never invoke this wrapper.
int __wrap_fsync(int fd)
{
    flushes++;
    int fault=__atomic_load_n(&fail_sync, __ATOMIC_RELAXED);
    if (fault && part_file(fd, fault==1 ? ".0" : ".0.tags"))
    {
        __atomic_store_n(&fail_sync, 0, __ATOMIC_RELAXED);
        errno=EIO; return -1;
    }
    if (converting==2 && part_file(fd, ".0")) stall();
    return __real_fsync(fd);
}

// Pause between the data and tag writes, or reject a tag write after private data changed.
static int before_write(int fd)
{
    if (count_tags && part_file(fd, ".0.tags")) tag_writes++;
    if ((converting==1 || fail_tag) && part_file(fd, ".0.tags"))
    {
        if (converting==1) stall();
        if (fail_tag) { fail_tag=0; errno=ENOSPC; return -1; }
    }
    return 0;
}

ssize_t __wrap_pwrite(int fd, const void *bytes, size_t count, off_t offset)
{
    return before_write(fd) ? -1 : __real_pwrite(fd, bytes, count, offset);
}

ssize_t __wrap_pwrite64(int fd, const void *bytes, size_t count, off_t offset)
{
    return before_write(fd) ? -1 : __real_pwrite64(fd, bytes, count, offset);
}

struct fixture { struct storage *store; int pause; char expected, next; };

// Execute exactly one physical batch at the selected fault point.
static void *convert(void *arg)
{
    struct fixture *fixture=arg;
    converting=fixture->pause;
    assert(storage_convert_encryption(fixture->store)==1);
    return NULL;
}

// Both the active range and the saved view must remain usable while conversion is stopped.
static void *foreground(void *arg)
{
    struct fixture *fixture=arg;
    struct storage *store=fixture->store;
    char value;
    assert(storage_read(store, &value, 1, 0)==1 && value==fixture->expected);
    assert(storage_read(store, &value, 1, 2*1024*1024)==1 && value=='A');
    assert(storage_write(store, &fixture->next, 1, 0)==1 && flushes==0);
    assert(storage_read(store, &value, 1, 0)==1 && value==fixture->next);
    struct storage_snapshot *saved=NULL;
    assert(!storage_snapshot_open(store, 1, &saved));
    assert(storage_snapshot_read(store, saved, &value, 1, 0)==1 && value=='A');
    storage_snapshot_close(store, saved);
    assert(!storage_sync(store));
    return NULL;
}

// A foreground operation must finish before the converter is allowed to continue.
static void check_stall(struct fixture fixture)
{
    pthread_t worker, client;
    paused=0; release_run=0;
    assert(!pthread_create(&worker, NULL, convert, &fixture));
    struct timespec deadline;
    assert(!clock_gettime(CLOCK_REALTIME, &deadline)); deadline.tv_sec+=5;
    pthread_mutex_lock(&gate);
    while (!paused) assert(!pthread_cond_timedwait(&wake, &gate, &deadline));
    pthread_mutex_unlock(&gate);
    assert(!pthread_create(&client, NULL, foreground, &fixture));
    assert(!clock_gettime(CLOCK_REALTIME, &deadline)); deadline.tv_sec+=5;
    assert(!pthread_timedjoin_np(client, NULL, &deadline));
    pthread_mutex_lock(&gate);
    release_run=1; pthread_cond_signal(&wake);
    pthread_mutex_unlock(&gate);
    assert(!pthread_join(worker, NULL));
}

// Drain the conversion, including metadata publication, from a stopped worker.
static void complete(struct storage *store)
{
    int step;
    do { step=storage_convert_encryption(store); assert(step>=0); } while (step);
}

int main(int argc, char **argv)
{
    assert(argc==2);
    struct storage *store=NULL;
    size_t mib=1024*1024, length=2*mib+4096;
    assert(!storage_open(&store, argv[1], 4*mib, 0, 3*mib, NULL, NULL, 0, 0, 0));
    char *bytes=malloc(length);
    assert(bytes);
    memset(bytes, 'A', length);
    assert(storage_write(store, bytes, length, 0)==(int)length);
    free(bytes);
    assert(!storage_snapshot_create(store, "saved"));
    assert(!storage_encrypt(store, "private test passphrase"));
    check_stall((struct fixture){store, 1, 'A', 'B'});
    complete(store);

    // FAT flush waits on IN_CLOSE_WRITE's underlying last close, even for buffered I/O.
    char *tag_path=NULL;
    assert(asprintf(&tag_path, "%s.0.tags", argv[1])>=0);
    int watch=inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
    assert(watch>=0 && inotify_add_watch(watch, tag_path, IN_CLOSE_WRITE)>=0);
    free(tag_path);
    assert(!storage_sync(store));
    char value='C';
    flushes=0; count_tags=1;
    assert(storage_write(store, &value, 1, 0)==1 && flushes==0 && tag_writes==1);
    count_tags=0;
    fail_tag=1; value='X';
    assert(storage_write(store, &value, 1, 0)==-ENOSPC && !fail_tag && flushes==0);
    assert(storage_read(store, &value, 1, 0)==1 && value=='C');
    for (int fault=1; fault<=2; fault++)
    {
        __atomic_store_n(&fail_sync, fault, __ATOMIC_RELAXED);
        assert(storage_sync(store)==-EIO && !__atomic_load_n(&fail_sync, __ATOMIC_RELAXED));
    }
    assert(!storage_sync(store));
    struct inotify_event closes;
    assert(read(watch, &closes, sizeof(closes))<0 && errno==EAGAIN);
    close(watch);
    assert(!storage_finish(store)); storage_close(store);
    assert(!storage_open_password(&store, argv[1], 0, 0, 0, NULL, NULL, 0, 0, 0, "private test passphrase"));
    assert(storage_read(store, &value, 1, 0)==1 && value=='C');
    assert(!storage_decrypt(store, "private test passphrase"));
    check_stall((struct fixture){store, 2, 'C', 'D'});
    complete(store);
    assert(!storage_finish(store)); storage_close(store);
    assert(!storage_open(&store, argv[1], 0, 0, 0, NULL, NULL, 0, 0, 0));
    assert(storage_read(store, &value, 1, 0)==1 && value=='D');
    assert(!storage_finish(store)); storage_close(store);
    puts("PASS: live I/O while either conversion plane is stalled, buffered COW retry and durable round trip");
    return 0;
}
