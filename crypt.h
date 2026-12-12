#ifndef DYNFILEFS_CRYPT_H
#define DYNFILEFS_CRYPT_H

#include "storage.h"

#define CRYPT_FORMAT 602
#define CRYPT_RECORD_OVERHEAD 56
#define CRYPT_BATCH_SLOTS 256

struct store_crypt;

int crypt_open(struct store_crypt **result, int directory, const char *path, const char *password);
int crypt_create(struct store_crypt **result, int directory, const char *path, const char *password);
void crypt_close(struct store_crypt *crypt);
int crypt_verify_password(const struct store_crypt *crypt, const char *password);
int crypt_password(struct store_crypt *crypt, const char *password);
int crypt_begin(struct store_crypt *crypt, enum storage_encryption mode, const uint64_t *parts, size_t count);
int crypt_complete(struct store_crypt *crypt);
int crypt_remove(int directory, const char *path, size_t parts);
enum storage_encryption crypt_mode(const struct store_crypt *crypt);
unsigned crypt_percent(const struct store_crypt *crypt);
int crypt_error(const struct store_crypt *crypt);
int crypt_stop(struct store_crypt *crypt, int error);

int crypt_is_sealed(const void *bytes, size_t length);
int crypt_seal(const struct store_crypt *crypt, const char *suffix, uint64_t position,
               const void *plain, size_t length, unsigned char **bytes);
int crypt_unseal(const struct store_crypt *crypt, const char *suffix, uint64_t position,
                 unsigned char *bytes, size_t available, unsigned char **plain, size_t *length);

int crypt_prepare_part(struct store_crypt *crypt, size_t part, uint64_t blocks);
int crypt_recover(struct store_crypt *crypt, uint64_t capacity);
int crypt_read(struct store_crypt *crypt, int fd, size_t part, uint64_t slot, void *bytes, size_t length, size_t offset);
int crypt_write(struct store_crypt *crypt, int fd, size_t part, uint64_t slot, const void *bytes, size_t count);
int crypt_sync_part(struct store_crypt *crypt, size_t part, int data_fd);
int crypt_sync_directory(struct store_crypt *crypt, int dirty);
size_t crypt_next(struct store_crypt *crypt, size_t *part, uint64_t *slot);
int crypt_convert(struct store_crypt *crypt, int fd, size_t part, uint64_t slot, size_t count, const unsigned char *live);

#endif
