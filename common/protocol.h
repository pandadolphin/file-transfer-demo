/*
 * protocol.h — Wire protocol definitions for fservd/fget file transfer
 *
 * Protocol framing:
 *   [4B length (network order)][1B type][payload ...]
 *   Length = sizeof(type) + sizeof(payload)
 *
 * All multi-byte integers on the wire are in network byte order (big-endian).
 */

#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

/* ---------- Constants ---------- */

#define MAX_FILENAME    255
#define MAX_PATH_LEN    1024                /* max file path length */
#define CHUNK_SIZE      (32 * 1024)         /* 32KB transfer chunks */
#define DELTA_BLOCK_SZ  (4 * 1024)          /* 4KB blocks for delta checksums */
#define MAX_MSG_SIZE    (8 * 1024 * 1024)   /* 8MB max message */
#define METADATA_SIZE   12                 /* FILE_METADATA: 8B size + 4B crc */
#define DEFAULT_PORT    8080

/* ---------- Message types ---------- */

enum msg_type {
    MSG_FILE_REQUEST   = 0x01,  /* C→S: [2B name_len][name] */
    MSG_FILE_METADATA  = 0x02,  /* S→C: [8B size][4B crc32] */
    MSG_FILE_DATA      = 0x03,  /* S→C: [4B offset][2B chunk_len][data] */
    MSG_FILE_COMPLETE  = 0x04,  /* S→C: [4B final_crc32] */
    MSG_ERROR          = 0x05,  /* S→C: [2B err_len][error string] */
    MSG_DELTA_REQUEST  = 0x10,  /* C→S: [2B name_len][name]
                                  *       [4B blk_sz][4B nblks][crc32 × N] */
    MSG_DELTA_DATA     = 0x11,  /* S→C: [4B n_instr][instructions...] */
};

/* Delta instruction types */
#define DELTA_COPY  0   /* Reuse local block: [1B type][4B block_idx] */
#define DELTA_DATA  1   /* New server data:   [1B type][4B len][bytes] */

/* ---------- In-memory message ---------- */

struct message {
    uint8_t  type;
    uint32_t payload_len;
    uint8_t  *payload;      /* heap-allocated, caller must msg_free() */
};

/* ---------- Network I/O ---------- */

/*
 * Send/receive all bytes, handling EINTR and partial transfers.
 * Returns number of bytes transferred, or -1 on error.
 */
ssize_t send_all(int fd, const void *buf, size_t len);
ssize_t recv_all(int fd, void *buf, size_t len);

/*
 * Send a framed message: [4B length][1B type][payload].
 * Returns 0 on success, -1 on error.
 */
int send_msg(int fd, uint8_t type, const void *payload, uint32_t payload_len);

/*
 * Receive a framed message. Allocates msg->payload (caller must msg_free()).
 * Returns 0 on success, -1 on error, -2 on clean disconnect (peer closed).
 */
int recv_msg(int fd, struct message *msg);

/* Free message payload. Safe to call on zero-initialized struct. */
void msg_free(struct message *msg);

/* Convenience: send an error message with a string */
int send_error(int fd, const char *errmsg);

/* ---------- Byte-order helpers ---------- */

/* Encode uint64_t to network byte order (big-endian) */
static inline void hton64(void *out, uint64_t val)
{
    uint8_t *p = (uint8_t *)out;
    p[0] = (uint8_t)(val >> 56);  p[1] = (uint8_t)(val >> 48);
    p[2] = (uint8_t)(val >> 40);  p[3] = (uint8_t)(val >> 32);
    p[4] = (uint8_t)(val >> 24);  p[5] = (uint8_t)(val >> 16);
    p[6] = (uint8_t)(val >> 8);   p[7] = (uint8_t)val;
}

/* Decode uint64_t from network byte order (big-endian) */
static inline uint64_t ntoh64(const void *buf)
{
    const uint8_t *p = (const uint8_t *)buf;
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8)  |  (uint64_t)p[7];
}

/* ---------- CRC32 (self-contained, no zlib) ---------- */

/* Initialize the CRC32 lookup table. Called once at startup. */
void crc32_init(void);

/* Update a running CRC32. Start with crc=0. */
uint32_t crc32_update(uint32_t crc, const void *buf, size_t len);

/* Compute CRC32 of an entire file (streaming). Returns 0 on error. */
uint32_t crc32_file(const char *path);

/* ---------- Filename validation ---------- */

/*
 * Validate that a filename is safe to serve:
 * - Non-empty, <= MAX_FILENAME chars
 * - No ".." or path separators
 * Returns 0 if valid, -1 if rejected.
 */
int validate_filename(const char *name);

#endif /* PROTOCOL_H */
