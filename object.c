// object.c — Content-addressable object store
//
// Every piece of data (file contents, directory listings, commits) is stored
// as an "object" named by its SHA-256 hash. Objects are stored under
// .pes/objects/XX/YYYYYY... where XX is the first two hex characters of the
// hash (directory sharding).
//
// PROVIDED functions: compute_hash, object_path, object_exists, hash_to_hex, hex_to_hash
// TODO functions:     object_write, object_read

#include "pes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <openssl/evp.h>

// ─── PROVIDED ────────────────────────────────────────────────────────────────

void hash_to_hex(const ObjectID *id, char *hex_out) {
    for (int i = 0; i < HASH_SIZE; i++) {
        sprintf(hex_out + i * 2, "%02x", id->hash[i]);
    }
    hex_out[HASH_HEX_SIZE] = '\0';
}

int hex_to_hash(const char *hex, ObjectID *id_out) {
    if (strlen(hex) < HASH_HEX_SIZE) return -1;
    for (int i = 0; i < HASH_SIZE; i++) {
        unsigned int byte;
        if (sscanf(hex + i * 2, "%2x", &byte) != 1) return -1;
        id_out->hash[i] = (uint8_t)byte;
    }
    return 0;
}

void compute_hash(const void *data, size_t len, ObjectID *id_out) {
    unsigned int hash_len;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    EVP_DigestUpdate(ctx, data, len);
    EVP_DigestFinal_ex(ctx, id_out->hash, &hash_len);
    EVP_MD_CTX_free(ctx);
}

// Get the filesystem path where an object should be stored.
// Format: .pes/objects/XX/YYYYYYYY...
// The first 2 hex chars form the shard directory; the rest is the filename.
void object_path(const ObjectID *id, char *path_out, size_t path_size) {
    char hex[HASH_HEX_SIZE + 1];
    hash_to_hex(id, hex);
    snprintf(path_out, path_size, "%s/%.2s/%s", OBJECTS_DIR, hex, hex + 2);
}

int object_exists(const ObjectID *id) {
    char path[512];
    object_path(id, path, sizeof(path));
    return access(path, F_OK) == 0;
}

static const char *object_type_name(ObjectType type) {
    switch (type) {
        case OBJ_BLOB: return "blob";
        case OBJ_TREE: return "tree";
        case OBJ_COMMIT: return "commit";
        default: return NULL;
    }
}

static int object_type_from_name(const char *name, size_t len, ObjectType *type_out) {
    if (len == 4 && strncmp(name, "blob", 4) == 0) {
        *type_out = OBJ_BLOB;
        return 0;
    }
    if (len == 4 && strncmp(name, "tree", 4) == 0) {
        *type_out = OBJ_TREE;
        return 0;
    }
    if (len == 6 && strncmp(name, "commit", 6) == 0) {
        *type_out = OBJ_COMMIT;
        return 0;
    }
    return -1;
}

// ─── TODO: Implement these ──────────────────────────────────────────────────

// Write an object to the store.
//
// Object format on disk:
//   "<type> <size>\0<data>"
//   where <type> is "blob", "tree", or "commit"
//   and <size> is the decimal string of the data length
//
// Steps:
//   1. Build the full object: header ("blob 16\0") + data
//   2. Compute SHA-256 hash of the FULL object (header + data)
//   3. Check if object already exists (deduplication) — if so, just return success
//   4. Create shard directory (.pes/objects/XX/) if it doesn't exist
//   5. Write to a temporary file in the same shard directory
//   6. fsync() the temporary file to ensure data reaches disk
//   7. rename() the temp file to the final path (atomic on POSIX)
//   8. Open and fsync() the shard directory to persist the rename
//   9. Store the computed hash in *id_out

// HINTS - Useful syscalls and functions for this phase:
//   - sprintf / snprintf : formatting the header string
//   - compute_hash       : hashing the combined header + data
//   - object_exists      : checking for deduplication
//   - mkdir              : creating the shard directory (use mode 0755)
//   - open, write, close : creating and writing to the temp file
//                          (Use O_CREAT | O_WRONLY | O_TRUNC, mode 0644)
//   - fsync              : flushing the file descriptor to disk
//   - rename             : atomically moving the temp file to the final path
//

//
// Returns 0 on success, -1 on error.
int object_write(ObjectType type, const void *data, size_t len, ObjectID *id_out) {
    if (!data || !id_out) return -1;

    const char *type_name = object_type_name(type);
    if (!type_name) return -1;

    char header[64];
    int header_len = snprintf(header, sizeof(header), "%s %zu", type_name, len);
    if (header_len <= 0 || (size_t)header_len >= sizeof(header) - 1) return -1;

    size_t full_len = (size_t)header_len + 1 + len;
    uint8_t *full_object = malloc(full_len);
    if (!full_object) return -1;

    memcpy(full_object, header, (size_t)header_len);
    full_object[header_len] = '\0';
    if (len > 0) memcpy(full_object + header_len + 1, data, len);

    compute_hash(full_object, full_len, id_out);
    if (object_exists(id_out)) {
        free(full_object);
        return 0;
    }

    char final_path[512];
    object_path(id_out, final_path, sizeof(final_path));

    char shard_path[512];
    snprintf(shard_path, sizeof(shard_path), "%s", final_path);
    char *slash = strrchr(shard_path, '/');
    if (!slash) {
        free(full_object);
        return -1;
    }
    *slash = '\0';

    if (mkdir(shard_path, 0755) != 0 && access(shard_path, F_OK) != 0) {
        free(full_object);
        return -1;
    }

    char tmp_path[560];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);

    int fd = open(tmp_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) {
        free(full_object);
        return -1;
    }

    size_t written_total = 0;
    while (written_total < full_len) {
        ssize_t w = write(fd, full_object + written_total, full_len - written_total);
        if (w <= 0) {
            close(fd);
            unlink(tmp_path);
            free(full_object);
            return -1;
        }
        written_total += (size_t)w;
    }

    if (fsync(fd) != 0) {
        close(fd);
        unlink(tmp_path);
        free(full_object);
        return -1;
    }
    close(fd);

    if (rename(tmp_path, final_path) != 0) {
        unlink(tmp_path);
        free(full_object);
        return -1;
    }

    int dirfd = open(shard_path, O_RDONLY | O_DIRECTORY);
    if (dirfd >= 0) {
        fsync(dirfd);
        close(dirfd);
    }

    free(full_object);
    return 0;
}

// Read an object from the store.
//
// Steps:
//   1. Build the file path from the hash using object_path()
//   2. Open and read the entire file
//   3. Parse the header to extract the type string and size
//   4. Verify integrity: recompute the SHA-256 of the file contents
//      and compare to the expected hash (from *id). Return -1 if mismatch.
//   5. Set *type_out to the parsed ObjectType
//   6. Allocate a buffer, copy the data portion (after the \0), set *data_out and *len_out
//
// HINTS - Useful syscalls and functions for this phase:
//   - object_path        : getting the target file path
//   - fopen, fread, fseek: reading the file into memory
//   - memchr             : safely finding the '\0' separating header and data
//   - strncmp            : parsing the type string ("blob", "tree", "commit")
//   - compute_hash       : re-hashing the read data for integrity verification
//   - memcmp             : comparing the computed hash against the requested hash
//   - malloc, memcpy     : allocating and returning the extracted data
//
// The caller is responsible for calling free(*data_out).
// Returns 0 on success, -1 on error (file not found, corrupt, etc.).
int object_read(const ObjectID *id, ObjectType *type_out, void **data_out, size_t *len_out) {
    if (!id || !type_out || !data_out || !len_out) return -1;

    char path[512];
    object_path(id, path, sizeof(path));

    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long file_size_long = ftell(f);
    if (file_size_long <= 0) {
        fclose(f);
        return -1;
    }
    size_t file_size = (size_t)file_size_long;
    rewind(f);

    uint8_t *buffer = malloc(file_size);
    if (!buffer) {
        fclose(f);
        return -1;
    }

    size_t bytes_read = fread(buffer, 1, file_size, f);
    fclose(f);
    if (bytes_read != file_size) {
        free(buffer);
        return -1;
    }

    ObjectID actual;
    compute_hash(buffer, file_size, &actual);
    if (memcmp(actual.hash, id->hash, HASH_SIZE) != 0) {
        free(buffer);
        return -1;
    }

    uint8_t *nul = memchr(buffer, '\0', file_size);
    if (!nul) {
        free(buffer);
        return -1;
    }

    char *space = memchr(buffer, ' ', (size_t)(nul - buffer));
    if (!space) {
        free(buffer);
        return -1;
    }

    if (object_type_from_name((const char *)buffer, (size_t)(space - (char *)buffer), type_out) != 0) {
        free(buffer);
        return -1;
    }

    unsigned long long parsed_len = strtoull(space + 1, NULL, 10);
    size_t payload_len = file_size - (size_t)((nul + 1) - buffer);
    if ((size_t)parsed_len != payload_len) {
        free(buffer);
        return -1;
    }

    void *payload = malloc(payload_len > 0 ? payload_len : 1);
    if (!payload) {
        free(buffer);
        return -1;
    }
    if (payload_len > 0) memcpy(payload, nul + 1, payload_len);

    *data_out = payload;
    *len_out = payload_len;
    free(buffer);
    return 0;
}
