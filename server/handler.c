/*
 * handler.c — Per-connection request handler for fservd
 *
 * Handles two request types:
 *   MSG_FILE_REQUEST  — full file transfer
 *   MSG_DELTA_REQUEST — delta transfer (only changed blocks)
 */

#include "handler.h"
#include "protocol.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <arpa/inet.h>

/* ----------------------------------------------------------------
 * Helper: build the full path to a file in the serving directory.
 * Returns 0 on success, -1 if the path would overflow.
 * ---------------------------------------------------------------- */
static int build_path(char *out, size_t out_sz,
                      const char *dir, const char *filename)
{
    int n = snprintf(out, out_sz, "%s/%s", dir, filename);
    if (n < 0 || (size_t)n >= out_sz)
        return -1;
    return 0;
}

/* ----------------------------------------------------------------
 * Handle MSG_FILE_REQUEST — full file transfer
 *
 * Flow: receive filename → validate → send METADATA → send DATA
 *       chunks → send COMPLETE with final CRC32.
 * ---------------------------------------------------------------- */
static int handle_file_request(int fd, const char *serve_dir,
                               const uint8_t *payload, uint32_t payload_len)
{
    FILE *fp = NULL;
    uint8_t *chunk_buf = NULL;
    uint8_t *meta_buf = NULL;
    int ret = -1;

    /* Parse filename from payload: [2B name_len][name] */
    if (payload_len < 2) {
        send_error(fd, "malformed request: too short");
        goto cleanup;
    }

    uint16_t name_len;
    memcpy(&name_len, payload, 2);
    name_len = ntohs(name_len);

    if (name_len == 0 || 2 + (uint32_t)name_len > payload_len) {
        send_error(fd, "malformed request: bad filename length");
        goto cleanup;
    }

    char filename[MAX_FILENAME + 1];
    if (name_len > MAX_FILENAME) {
        send_error(fd, "filename too long");
        goto cleanup;
    }
    memcpy(filename, payload + 2, name_len);
    filename[name_len] = '\0';

    LOG_INFO("file request: '%s'", filename);

    /* Validate filename (path traversal, control chars, etc.) */
    if (validate_filename(filename) < 0) {
        LOG_WARN("rejected invalid filename: '%s'", filename);
        send_error(fd, "invalid filename");
        goto cleanup;
    }

    /* Open the file */
    char path[MAX_PATH_LEN];
    if (build_path(path, sizeof(path), serve_dir, filename) < 0) {
        send_error(fd, "path too long");
        goto cleanup;
    }

    fp = fopen(path, "rb");
    if (!fp) {
        LOG_WARN("file not found: '%s'", path);
        send_error(fd, "file not found");
        goto cleanup;
    }

    /* Get file size */
    struct stat st;
    if (fstat(fileno(fp), &st) < 0) {
        send_error(fd, "cannot stat file");
        goto cleanup;
    }
    uint64_t file_size = (uint64_t)st.st_size;

    /* Compute CRC32 of the file */
    uint32_t file_crc = crc32_file(path);

    /* Send FILE_METADATA: [8B size][4B crc32] */
    meta_buf = malloc(METADATA_SIZE);
    if (!meta_buf) {
        send_error(fd, "server internal error");
        goto cleanup;
    }
    uint32_t net_crc;

    hton64(meta_buf, file_size);
    net_crc = htonl(file_crc);
    memcpy(meta_buf + 8, &net_crc, 4);

    if (send_msg(fd, MSG_FILE_METADATA, meta_buf, METADATA_SIZE) < 0)
        goto cleanup;

    LOG_INFO("sending '%s' (%llu bytes, crc32=0x%08x)",
             filename, (unsigned long long)file_size, file_crc);

    /* Send file data in chunks */
    chunk_buf = malloc(4 + 2 + CHUNK_SIZE);  /* [4B offset][2B len][data] */
    if (!chunk_buf) {
        send_error(fd, "server internal error");
        goto cleanup;
    }

    uint32_t offset = 0;
    rewind(fp);

    while (offset < file_size) {
        size_t to_read = CHUNK_SIZE;
        if (file_size - offset < to_read)
            to_read = (size_t)(file_size - offset);

        size_t n = fread(chunk_buf + 6, 1, to_read, fp);
        if (n == 0) {
            if (ferror(fp)) {
                LOG_ERR("read error on '%s': %s", path, strerror(errno));
                send_error(fd, "file read error");
                goto cleanup;
            }
            break;  /* EOF */
        }

        /* Build chunk payload: [4B offset][2B chunk_len][data] */
        uint32_t net_offset = htonl(offset);
        uint16_t net_chunk_len = htons((uint16_t)n);
        memcpy(chunk_buf, &net_offset, 4);
        memcpy(chunk_buf + 4, &net_chunk_len, 2);

        if (send_msg(fd, MSG_FILE_DATA, chunk_buf, (uint32_t)(6 + n)) < 0)
            goto cleanup;

        offset += (uint32_t)n;
        LOG_DEBUG("sent chunk: offset=%u len=%zu", offset - (uint32_t)n, n);
    }

    /* Send FILE_COMPLETE: [4B final_crc32] */
    net_crc = htonl(file_crc);
    if (send_msg(fd, MSG_FILE_COMPLETE, &net_crc, 4) < 0)
        goto cleanup;

    LOG_INFO("transfer complete: '%s'", filename);
    ret = 0;

cleanup:
    free(chunk_buf);
    free(meta_buf);
    if (fp) fclose(fp);
    return ret;
}

/* ----------------------------------------------------------------
 * Handle MSG_DELTA_REQUEST — delta transfer
 *
 * Payload: [2B name_len][name][4B block_size][4B num_blocks][4B crc32 × N]
 *
 * For each block in the server file, compare CRC32 with client's
 * checksum. If match → emit COPY instruction; otherwise → emit DATA.
 * ---------------------------------------------------------------- */
static int handle_delta_request(int fd, const char *serve_dir,
                                const uint8_t *payload, uint32_t payload_len)
{
    FILE *fp = NULL;
    uint8_t *delta_buf = NULL;
    uint8_t *meta_buf = NULL;
    uint32_t *client_crcs = NULL;
    int ret = -1;

    /* Parse: [2B name_len][name][4B block_size][4B num_blocks][crcs...] */
    if (payload_len < 2) {
        send_error(fd, "malformed delta request");
        goto cleanup;
    }

    uint16_t name_len;
    memcpy(&name_len, payload, 2);
    name_len = ntohs(name_len);

    uint32_t hdr_size = 2 + name_len + 4 + 4;
    if (name_len == 0 || hdr_size > payload_len) {
        send_error(fd, "malformed delta request");
        goto cleanup;
    }

    char filename[MAX_FILENAME + 1];
    if (name_len > MAX_FILENAME) {
        send_error(fd, "filename too long");
        goto cleanup;
    }
    memcpy(filename, payload + 2, name_len);
    filename[name_len] = '\0';

    LOG_INFO("delta request: '%s'", filename);

    if (validate_filename(filename) < 0) {
        LOG_WARN("rejected invalid filename: '%s'", filename);
        send_error(fd, "invalid filename");
        goto cleanup;
    }

    uint32_t block_size, num_blocks;
    memcpy(&block_size, payload + 2 + name_len, 4);
    memcpy(&num_blocks, payload + 2 + name_len + 4, 4);
    block_size = ntohl(block_size);
    num_blocks = ntohl(num_blocks);

    /*
     * Enforce that block_size matches the protocol constant.  The client
     * reconstructs COPY blocks using DELTA_BLOCK_SZ, so accepting a
     * different value would silently produce corrupt output.  This also
     * prevents a stack buffer overflow — block_buf[] below is sized to
     * max(DELTA_BLOCK_SZ, CHUNK_SIZE), not to an arbitrary client value.
     */
    if (block_size != DELTA_BLOCK_SZ) {
        send_error(fd, "unsupported block size");
        goto cleanup;
    }

    /* Open server file early so we can validate num_blocks */
    char path[MAX_PATH_LEN];
    if (build_path(path, sizeof(path), serve_dir, filename) < 0) {
        send_error(fd, "path too long");
        goto cleanup;
    }

    fp = fopen(path, "rb");
    if (!fp) {
        LOG_WARN("file not found: '%s'", path);
        send_error(fd, "file not found");
        goto cleanup;
    }

    struct stat st;
    if (fstat(fileno(fp), &st) < 0) {
        send_error(fd, "cannot stat file");
        goto cleanup;
    }

    /* Validate num_blocks against actual file size to prevent
     * a malicious client from requesting an enormous allocation.
     * This also guards against the integer overflow in the
     * payload-length check below (num_blocks * 4 could wrap). */
    uint64_t file_size = (uint64_t)st.st_size;
    uint32_t max_blocks = (uint32_t)((file_size + DELTA_BLOCK_SZ - 1)
                                     / DELTA_BLOCK_SZ);
    if (num_blocks > max_blocks) {
        send_error(fd, "invalid block count");
        goto cleanup;
    }

    /* Verify we have all the checksums (safe from overflow now
     * that num_blocks is bounded by file size / block size) */
    uint32_t expected_payload = hdr_size + num_blocks * 4;
    if (payload_len < expected_payload) {
        send_error(fd, "missing checksums in delta request");
        goto cleanup;
    }

    /* Extract client checksums (convert from network order) */
    client_crcs = malloc(num_blocks * sizeof(uint32_t));
    if (!client_crcs && num_blocks > 0) {
        send_error(fd, "server internal error");
        goto cleanup;
    }
    for (uint32_t i = 0; i < num_blocks; i++) {
        uint32_t net_crc;
        memcpy(&net_crc, payload + hdr_size + i * 4, 4);
        client_crcs[i] = ntohl(net_crc);
    }
    uint32_t file_crc = crc32_file(path);

    /* Compute number of blocks in server file */
    uint32_t server_blocks =
        (uint32_t)((file_size + block_size - 1) / block_size);

    /*
     * Build delta instructions buffer.
     * Worst case: all DATA instructions =
     *   4 (header) + server_blocks * (1 + 4 + block_size)
     * We allocate the worst-case size up front.
     */
    size_t delta_cap = 4 + server_blocks * (size_t)(5 + block_size);
    if (delta_cap > MAX_MSG_SIZE) {
        /* File too large for single delta message — fall back */
        send_error(fd, "file too large for delta transfer");
        goto cleanup;
    }
    delta_buf = malloc(delta_cap);
    if (!delta_buf) {
        send_error(fd, "server internal error");
        goto cleanup;
    }

    uint32_t n_instr = 0;
    size_t delta_len = 4;  /* Reserve space for instruction count header */
    uint8_t block_buf[DELTA_BLOCK_SZ > CHUNK_SIZE
                      ? DELTA_BLOCK_SZ : CHUNK_SIZE];

    rewind(fp);
    for (uint32_t i = 0; i < server_blocks; i++) {
        size_t to_read = block_size;
        if (i == server_blocks - 1 && file_size % block_size != 0)
            to_read = (size_t)(file_size % block_size);

        size_t n = fread(block_buf, 1, to_read, fp);
        if (n == 0) break;

        uint32_t server_blk_crc = crc32_update(0, block_buf, n);

        if (i < num_blocks && server_blk_crc == client_crcs[i]) {
            /* COPY instruction: [1B type=0][4B block_index] */
            delta_buf[delta_len++] = DELTA_COPY;
            uint32_t net_idx = htonl(i);
            memcpy(delta_buf + delta_len, &net_idx, 4);
            delta_len += 4;
            LOG_DEBUG("delta: COPY block %u", i);
        } else {
            /* DATA instruction: [1B type=1][4B length][bytes] */
            delta_buf[delta_len++] = DELTA_DATA;
            uint32_t net_n = htonl((uint32_t)n);
            memcpy(delta_buf + delta_len, &net_n, 4);
            delta_len += 4;
            memcpy(delta_buf + delta_len, block_buf, n);
            delta_len += n;
            LOG_DEBUG("delta: DATA block %u (%zu bytes)", i, n);
        }
        n_instr++;
    }

    /* Write instruction count at the start */
    uint32_t net_n_instr = htonl(n_instr);
    memcpy(delta_buf, &net_n_instr, 4);

    /* Count bandwidth savings */
    size_t data_only = 0;
    for (size_t off = 4; off < delta_len; ) {
        if (delta_buf[off] == DELTA_COPY) {
            off += 5;
        } else {
            uint32_t dlen;
            memcpy(&dlen, delta_buf + off + 1, 4);
            dlen = ntohl(dlen);
            data_only += dlen;
            off += 5 + dlen;
        }
    }
    double saving = file_size > 0
        ? (1.0 - (double)data_only / (double)file_size) * 100.0
        : 0.0;
    LOG_INFO("delta: %u instructions, %zu bytes new data "
             "(file: %llu bytes, saving %.0f%%)",
             n_instr, data_only,
             (unsigned long long)file_size, saving);

    /* Send FILE_METADATA: [8B size][4B crc32] */
    meta_buf = malloc(METADATA_SIZE);
    if (!meta_buf) goto cleanup;

    hton64(meta_buf, file_size);
    uint32_t net_crc = htonl(file_crc);
    memcpy(meta_buf + 8, &net_crc, 4);

    if (send_msg(fd, MSG_FILE_METADATA, meta_buf, METADATA_SIZE) < 0)
        goto cleanup;

    /* Send DELTA_DATA */
    if (send_msg(fd, MSG_DELTA_DATA, delta_buf, (uint32_t)delta_len) < 0)
        goto cleanup;

    /* Send FILE_COMPLETE: [4B final_crc32] */
    net_crc = htonl(file_crc);
    if (send_msg(fd, MSG_FILE_COMPLETE, &net_crc, 4) < 0)
        goto cleanup;

    LOG_INFO("delta transfer complete: '%s'", filename);
    ret = 0;

cleanup:
    free(delta_buf);
    free(meta_buf);
    free(client_crcs);
    if (fp) fclose(fp);
    return ret;
}

/* ================================================================
 * Public entry point: handle one client connection
 * ================================================================ */

void handle_client(int client_fd, const char *serve_dir)
{
    struct message msg;
    memset(&msg, 0, sizeof(msg));

    if (recv_msg(client_fd, &msg) < 0) {
        LOG_WARN("failed to receive request from client");
        return;
    }

    switch (msg.type) {
    case MSG_FILE_REQUEST:
        handle_file_request(client_fd, serve_dir, msg.payload, msg.payload_len);
        break;

    case MSG_DELTA_REQUEST:
        handle_delta_request(client_fd, serve_dir,
                             msg.payload, msg.payload_len);
        break;

    default:
        LOG_WARN("unknown message type 0x%02x", msg.type);
        send_error(client_fd, "unknown request type");
        break;
    }

    msg_free(&msg);
}
