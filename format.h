#ifndef DYNFILEFS_FORMAT_H
#define DYNFILEFS_FORMAT_H

#include "storage.h"
#include <limits.h>

struct snapshot
{
    uint64_t size, part_size, slots;
    size_t root_count;
    uint64_t *root, *bits;
    uint64_t sequence;
    uint64_t id, parent, created;
    char name[DYN_NAME_MAX+1];
};
struct store_crypt;

int read_at(int fd, void *buffer, size_t size, off_t offset);
int write_at(int fd, const void *buffer, size_t size, off_t offset);
int storage_path(const char *path, int *directory, char **name);
int storage_name(char *name, const char *path, const char *suffix);
int open_suffix(int directory, const char *path, const char *suffix, int flags);
int lock_storage(int directory, const char *path);
int unlock_storage(int directory, const char *path, int fd);
int sync_directory(int directory, const char *path);
uint64_t metadata_checksum(const unsigned char *bytes, size_t size);
int snapshot_length(const struct snapshot *snapshot, size_t *length);
int snapshot_validate(const struct snapshot *snapshot);
int snapshot_load(int fd, struct snapshot *snapshot);
int snapshot_decode(unsigned char *bytes, size_t available, struct snapshot *snapshot);
int snapshot_read_at(int directory, const char *path, const char *suffix, struct snapshot *snapshot);
int snapshot_ids(int directory, const char *path, uint64_t **ids, size_t *count);
int snapshot_write(int fd, const struct snapshot *snapshot);
int snapshot_replace(int directory, const char *path, const char *suffix, const struct snapshot *snapshot, int *published);
int snapshot_publish(int directory, const char *path, const struct snapshot *snapshot);
int snapshot_open(int directory, const char *path, const char *password, struct store_crypt **crypt, struct snapshot *snapshot);
int snapshot_read_crypt(int directory, const char *path, const char *suffix, const struct store_crypt *crypt, struct snapshot *snapshot);
int snapshot_replace_crypt(int directory, const char *path, const char *suffix, const struct snapshot *snapshot,
                           const struct store_crypt *crypt, int padding, int *published);
int snapshot_ids_crypt(int directory, const char *path, const struct store_crypt *crypt, uint64_t **ids, size_t *count);
int snapshot_convert_crypt(int directory, const char *path, const char *suffix, const struct store_crypt *crypt);
void snapshot_free(struct snapshot *snapshot);
int migration_convert(int directory, const char *path);

#endif
