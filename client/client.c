/*
 * client.c — fget: firmware/config file download client
 *
 * Usage: fget -f <filename> [-h <host>] [-p <port>] [-o <output>] [-d] [-v]
 *
 * Downloads a file from fservd. Supports two modes:
 *   - Full transfer (default): downloads the entire file
 *   - Delta transfer (-d): sends block checksums of an existing local copy,
 *     receives only the changed blocks, and reconstructs the new version
 *
 * Both modes use atomic writes (.part file + rename) to prevent corrupt
 * output on interrupted transfers.
 */

#include "protocol.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <time.h>
#include <signal.h>

#define MAX_RETRIES     5
#define RET_SERVER_BUSY -2   /* Server rejected: at connection limit */

/* ----------------------------------------------------------------
 * Connect to server
 * ---------------------------------------------------------------- */
static int connect_to_server(const char *host, int port)
{
    struct addrinfo hints, *res, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    int err = getaddrinfo(host, port_str, &hints, &res);
    if (err != 0) {
        LOG_ERR("getaddrinfo(%s): %s", host, gai_strerror(err));
        return -1;
    }

    int fd = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        LOG_ERR("cannot connect to %s:%d: %s", host, port, strerror(errno));
        return -1;
    }

    LOG_INFO("connected to %s:%d", host, port);
    return fd;
}

/* ----------------------------------------------------------------
 * Check if server sent an error message
 * ---------------------------------------------------------------- */
static int check_error(const struct message *msg)
{
    if (msg->type == MSG_ERROR) {
        /* Payload: [2B len][string] */
        char errbuf[512] = {0};
        if (msg->payload_len >= 2) {
            uint16_t elen;
            memcpy(&elen, msg->payload, 2);
            elen = ntohs(elen);
            if (elen > 0 && 2 + (uint32_t)elen <= msg->payload_len) {
                size_t copy = elen < sizeof(errbuf) - 1
                    ? elen : sizeof(errbuf) - 1;
                memcpy(errbuf, msg->payload + 2, copy);
                errbuf[copy] = '\0';
                LOG_ERR("server error: %s", errbuf);
            }
        } else {
            LOG_ERR("server returned error (no details)");
        }
        if (strstr(errbuf, "server busy"))
            return RET_SERVER_BUSY;
        return -1;
    }
    return 0;
}

/* ----------------------------------------------------------------
 * Full file download
 * ---------------------------------------------------------------- */
static int download_file(int sockfd, const char *filename,
                         const char *output_path)
{
    FILE *fp = NULL;

    /* Build FILE_REQUEST payload: [2B name_len][name] */
    uint16_t name_len = (uint16_t)strlen(filename);
    uint32_t req_len = 2 + name_len;
    uint8_t *req = malloc(req_len);
    if (!req) return -1;

    uint16_t net_name_len = htons(name_len);
    memcpy(req, &net_name_len, 2);
    memcpy(req + 2, filename, name_len);

    if (send_msg(sockfd, MSG_FILE_REQUEST, req, req_len) < 0) {
        free(req);
        /* Server may have sent an error (e.g. "busy") before we could
         * send.  Try reading it so we can return the right code. */
        struct message errmsg;
        if (recv_msg(sockfd, &errmsg) == 0) {
            int err = check_error(&errmsg);
            msg_free(&errmsg);
            return err;
        }
        return -1;
    }
    free(req);

    /* Receive FILE_METADATA (or ERROR) */
    struct message msg;
    if (recv_msg(sockfd, &msg) < 0)
        return -1;
    int err = check_error(&msg);
    if (err < 0) {
        msg_free(&msg);
        return err;   /* propagate RET_SERVER_BUSY */
    }
    if (msg.type != MSG_FILE_METADATA || msg.payload_len < METADATA_SIZE) {
        LOG_ERR("unexpected response type 0x%02x", msg.type);
        msg_free(&msg);
        return -1;
    }

    uint64_t file_size = ntoh64(msg.payload);
    uint32_t expected_crc;
    memcpy(&expected_crc, msg.payload + 8, 4);
    expected_crc = ntohl(expected_crc);
    msg_free(&msg);

    LOG_INFO("receiving '%s' (%llu bytes, expected crc32=0x%08x)",
             filename, (unsigned long long)file_size, expected_crc);

    /* Open .part file for atomic write */
    char part_path[MAX_PATH_LEN];
    snprintf(part_path, sizeof(part_path), "%s.part", output_path);

    fp = fopen(part_path, "wb");
    if (!fp) {
        LOG_ERR("cannot open '%s': %s", part_path, strerror(errno));
        return -1;
    }

    /* Receive FILE_DATA chunks until FILE_COMPLETE */
    uint64_t received = 0;
    while (1) {
        if (recv_msg(sockfd, &msg) < 0)
            goto cleanup;

        if (check_error(&msg) < 0) {
            msg_free(&msg);
            goto cleanup;
        }

        if (msg.type == MSG_FILE_COMPLETE) {
            /* Parse final CRC32 from server */
            if (msg.payload_len >= 4) {
                uint32_t final_crc;
                memcpy(&final_crc, msg.payload, 4);
                final_crc = ntohl(final_crc);
                LOG_DEBUG("FILE_COMPLETE: final_crc=0x%08x", final_crc);
            }
            msg_free(&msg);
            break;
        }

        if (msg.type != MSG_FILE_DATA || msg.payload_len < 6) {
            LOG_ERR("unexpected message type 0x%02x during transfer", msg.type);
            msg_free(&msg);
            goto cleanup;
        }

        /* Parse: [4B offset][2B chunk_len][data] */
        uint16_t chunk_len;
        memcpy(&chunk_len, msg.payload + 4, 2);
        chunk_len = ntohs(chunk_len);

        if (6 + (uint32_t)chunk_len > msg.payload_len) {
            LOG_ERR("chunk payload mismatch");
            msg_free(&msg);
            goto cleanup;
        }

        if (fwrite(msg.payload + 6, 1, chunk_len, fp) != chunk_len) {
            LOG_ERR("write error: %s", strerror(errno));
            msg_free(&msg);
            goto cleanup;
        }
        received += chunk_len;
        msg_free(&msg);
    }

    fclose(fp);
    fp = NULL;

    /* Verify CRC32 of downloaded file */
    uint32_t actual_crc = crc32_file(part_path);
    if (actual_crc != expected_crc) {
        LOG_ERR("CRC32 mismatch: expected 0x%08x, got 0x%08x",
                expected_crc, actual_crc);
        unlink(part_path);
        return -1;
    }

    /* Atomic rename .part → final */
    if (rename(part_path, output_path) < 0) {
        LOG_ERR("rename '%s' → '%s': %s", part_path, output_path,
                strerror(errno));
        unlink(part_path);
        return -1;
    }

    LOG_INFO("download complete: '%s' (%llu bytes, crc32=0x%08x)",
             output_path, (unsigned long long)received, actual_crc);
    return 0;

cleanup:
    if (fp) fclose(fp);
    unlink(part_path);
    return -1;
}

/* ----------------------------------------------------------------
 * Compute block checksums of a local file for delta request
 * ---------------------------------------------------------------- */
static uint32_t *compute_block_checksums(const char *path, int *num_blocks_out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        LOG_ERR("cannot open '%s': %s", path, strerror(errno));
        return NULL;
    }

    struct stat st;
    if (fstat(fileno(fp), &st) < 0) {
        fclose(fp);
        return NULL;
    }
    uint64_t file_size = (uint64_t)st.st_size;
    int nblocks = (int)((file_size + DELTA_BLOCK_SZ - 1) / DELTA_BLOCK_SZ);

    uint32_t *checksums = malloc((size_t)nblocks * sizeof(uint32_t));
    if (!checksums && nblocks > 0) {
        fclose(fp);
        return NULL;
    }

    uint8_t buf[DELTA_BLOCK_SZ];
    for (int i = 0; i < nblocks; i++) {
        size_t n = fread(buf, 1, DELTA_BLOCK_SZ, fp);
        if (n == 0) break;
        checksums[i] = crc32_update(0, buf, n);
    }

    fclose(fp);
    *num_blocks_out = nblocks;
    return checksums;
}

/* ----------------------------------------------------------------
 * Reconstruct file from delta instructions + old local copy
 *
 * Delta payload: [4B n_instr][instructions...]
 *   COPY: [1B type=0][4B block_index]
 *   DATA: [1B type=1][4B length][bytes]
 * ---------------------------------------------------------------- */
static int reconstruct_from_delta(const char *old_path, const char *part_path,
                                  const uint8_t *payload, uint32_t payload_len)
{
    FILE *old_fp = NULL;
    FILE *new_fp = NULL;
    int ret = -1;

    if (payload_len < 4) {
        LOG_ERR("delta payload too short");
        return -1;
    }

    uint32_t n_instr;
    memcpy(&n_instr, payload, 4);
    n_instr = ntohl(n_instr);

    old_fp = fopen(old_path, "rb");
    if (!old_fp) {
        LOG_ERR("cannot open old file '%s': %s", old_path, strerror(errno));
        goto cleanup;
    }

    new_fp = fopen(part_path, "wb");
    if (!new_fp) {
        LOG_ERR("cannot open '%s': %s", part_path, strerror(errno));
        goto cleanup;
    }

    uint32_t off = 4;  /* Skip instruction count */
    uint8_t block_buf[DELTA_BLOCK_SZ];

    for (uint32_t i = 0; i < n_instr; i++) {
        if (off >= payload_len) {
            LOG_ERR("delta: unexpected end of instructions "
                    "at %u/%u", i, n_instr);
            goto cleanup;
        }

        uint8_t itype = payload[off++];

        if (itype == DELTA_COPY) {
            /* [4B block_index] */
            if (off + 4 > payload_len) {
                LOG_ERR("delta: truncated COPY instruction");
                goto cleanup;
            }
            uint32_t block_idx;
            memcpy(&block_idx, payload + off, 4);
            block_idx = ntohl(block_idx);
            off += 4;

            /* Seek to block in old file and copy */
            long seek_pos = (long)block_idx * DELTA_BLOCK_SZ;
            if (fseek(old_fp, seek_pos, SEEK_SET) < 0) {
                LOG_ERR("delta: seek failed in old file");
                goto cleanup;
            }
            size_t n = fread(block_buf, 1, DELTA_BLOCK_SZ, old_fp);
            if (n == 0) {
                LOG_ERR("delta: read failed at block %u", block_idx);
                goto cleanup;
            }
            if (fwrite(block_buf, 1, n, new_fp) != n) {
                LOG_ERR("delta: write failed");
                goto cleanup;
            }
            LOG_DEBUG("delta reconstruct: COPY block %u "
                      "(%zu bytes)", block_idx, n);
        } else if (itype == DELTA_DATA) {
            /* [4B length][bytes] */
            if (off + 4 > payload_len) {
                LOG_ERR("delta: truncated DATA instruction");
                goto cleanup;
            }
            uint32_t data_len;
            memcpy(&data_len, payload + off, 4);
            data_len = ntohl(data_len);
            off += 4;

            if (off + data_len > payload_len) {
                LOG_ERR("delta: DATA length exceeds payload (%u + %u > %u)",
                        off, data_len, payload_len);
                goto cleanup;
            }
            if (fwrite(payload + off, 1, data_len, new_fp) != data_len) {
                LOG_ERR("delta: write failed");
                goto cleanup;
            }
            off += data_len;
            LOG_DEBUG("delta reconstruct: DATA %u bytes", data_len);
        } else {
            LOG_ERR("delta: unknown instruction type %u", itype);
            goto cleanup;
        }
    }

    ret = 0;

cleanup:
    if (old_fp) fclose(old_fp);
    if (new_fp) fclose(new_fp);
    return ret;
}

/* ----------------------------------------------------------------
 * Delta file download
 * ---------------------------------------------------------------- */
static int download_delta(int sockfd, const char *filename,
                          const char *local_path, const char *output_path)
{
    uint8_t *req = NULL;

    /* Compute block checksums of existing local file */
    int num_blocks = 0;
    uint32_t *checksums = compute_block_checksums(local_path, &num_blocks);
    if (!checksums) {
        LOG_ERR("cannot compute checksums of '%s'", local_path);
        return -1;
    }

    LOG_INFO("delta request: '%s' (%d blocks of %d bytes each)",
             filename, num_blocks, DELTA_BLOCK_SZ);

    /* Build DELTA_REQUEST payload:
     * [2B name_len][name][4B block_size][4B num_blocks][4B crc32 × N] */
    uint16_t name_len = (uint16_t)strlen(filename);
    uint32_t req_len = 2 + name_len + 4 + 4 + (uint32_t)num_blocks * 4;
    req = malloc(req_len);
    if (!req) {
        free(checksums);
        return -1;
    }

    uint32_t off = 0;
    uint16_t net_name_len = htons(name_len);
    memcpy(req + off, &net_name_len, 2);   off += 2;
    memcpy(req + off, filename, name_len);  off += name_len;

    uint32_t net_blksz = htonl(DELTA_BLOCK_SZ);
    memcpy(req + off, &net_blksz, 4);      off += 4;

    uint32_t net_nblks = htonl((uint32_t)num_blocks);
    memcpy(req + off, &net_nblks, 4);      off += 4;

    for (int i = 0; i < num_blocks; i++) {
        uint32_t net_crc = htonl(checksums[i]);
        memcpy(req + off, &net_crc, 4);
        off += 4;
    }
    free(checksums);

    if (send_msg(sockfd, MSG_DELTA_REQUEST, req, req_len) < 0) {
        /* Server may have sent an error before we could send */
        struct message errmsg;
        if (recv_msg(sockfd, &errmsg) == 0) {
            int e = check_error(&errmsg);
            msg_free(&errmsg);
            free(req);
            return e;
        }
        goto cleanup;
    }
    free(req);
    req = NULL;

    int err;
    /* Receive FILE_METADATA */
    struct message msg;
    if (recv_msg(sockfd, &msg) < 0)
        return -1;
    err = check_error(&msg);
    if (err < 0) {
        msg_free(&msg);
        return err;   /* propagate RET_SERVER_BUSY */
    }
    if (msg.type != MSG_FILE_METADATA || msg.payload_len < METADATA_SIZE) {
        LOG_ERR("expected FILE_METADATA, got type 0x%02x", msg.type);
        msg_free(&msg);
        return -1;
    }

    uint64_t file_size = ntoh64(msg.payload);
    uint32_t expected_crc;
    memcpy(&expected_crc, msg.payload + 8, 4);
    expected_crc = ntohl(expected_crc);
    msg_free(&msg);

    LOG_INFO("delta: new file size=%llu, crc32=0x%08x",
             (unsigned long long)file_size, expected_crc);

    /* Receive DELTA_DATA */
    if (recv_msg(sockfd, &msg) < 0)
        return -1;
    if (check_error(&msg) < 0) {
        msg_free(&msg);
        return -1;
    }
    if (msg.type != MSG_DELTA_DATA) {
        LOG_ERR("expected DELTA_DATA, got type 0x%02x", msg.type);
        msg_free(&msg);
        return -1;
    }

    /* Reconstruct file from delta + old copy */
    char part_path[MAX_PATH_LEN];
    snprintf(part_path, sizeof(part_path), "%s.part", output_path);

    if (reconstruct_from_delta(local_path, part_path,
                               msg.payload, msg.payload_len) < 0) {
        msg_free(&msg);
        unlink(part_path);
        return -1;
    }
    msg_free(&msg);

    /* Receive FILE_COMPLETE */
    if (recv_msg(sockfd, &msg) < 0) {
        unlink(part_path);
        return -1;
    }
    if (msg.type != MSG_FILE_COMPLETE) {
        LOG_ERR("expected FILE_COMPLETE, got type 0x%02x", msg.type);
        msg_free(&msg);
        unlink(part_path);
        return -1;
    }
    msg_free(&msg);

    /* Verify CRC32 */
    uint32_t actual_crc = crc32_file(part_path);
    if (actual_crc != expected_crc) {
        LOG_ERR("CRC32 mismatch: expected 0x%08x, got 0x%08x",
                expected_crc, actual_crc);
        unlink(part_path);
        return -1;
    }

    /* Atomic rename */
    if (rename(part_path, output_path) < 0) {
        LOG_ERR("rename '%s' → '%s': %s", part_path, output_path,
                strerror(errno));
        unlink(part_path);
        return -1;
    }

    LOG_INFO("delta download complete: '%s' (crc32=0x%08x)",
             output_path, actual_crc);
    return 0;

cleanup:
    free(req);
    return -1;
}

/* ================================================================
 * Usage
 * ================================================================ */
static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s -f <filename> [-h <host>] [-p <port>]"
            " [-o <output>] [-d] [-v]\n"
            "\n"
            "  -f FILE   Remote filename to download (required)\n"
            "  -h HOST   Server hostname/IP (default: localhost)\n"
            "  -p PORT   Server port (default: %d)\n"
            "  -o PATH   Local output path (default: same as -f)\n"
            "  -d        Delta mode (requires existing file at -o path)\n"
            "  -v        Verbose logging\n",
            prog, DEFAULT_PORT);
}

/* ================================================================
 * Main
 * ================================================================ */
int main(int argc, char *argv[])
{
    const char *host = "localhost";
    const char *filename = NULL;
    const char *output = NULL;
    int port = DEFAULT_PORT;
    int delta_mode = 0;
    int opt;

    while ((opt = getopt(argc, argv, "h:p:f:o:dv")) != -1) {
        switch (opt) {
        case 'h':
            host = optarg;
            break;
        case 'p':
            port = atoi(optarg);
            if (port <= 0 || port > 65535) {
                fprintf(stderr, "Invalid port: %s\n", optarg);
                return 1;
            }
            break;
        case 'f':
            filename = optarg;
            break;
        case 'o':
            output = optarg;
            break;
        case 'd':
            delta_mode = 1;
            break;
        case 'v':
            g_verbose = 1;
            break;
        default:
            usage(argv[0]);
            return 1;
        }
    }

    if (!filename) {
        fprintf(stderr, "Error: -f <filename> is required\n");
        usage(argv[0]);
        return 1;
    }

    if (!output)
        output = filename;

    /* Initialize CRC32 table */
    crc32_init();

    /* Ignore SIGPIPE — handle send errors via return codes */
    signal(SIGPIPE, SIG_IGN);

    /* Delta mode: verify local file exists */
    if (delta_mode) {
        struct stat st;
        if (stat(output, &st) < 0) {
            fprintf(stderr, "Error: delta mode requires existing file at '%s'\n"
                            "  (no silent fallback to full transfer — "
                            "this is likely a misconfiguration)\n", output);
            return 1;
        }
        LOG_INFO("delta mode: using existing '%s' as base", output);
    }

    /* Seed PRNG for retry jitter */
    srand((unsigned)time(NULL) ^ (unsigned)getpid());

    int ret = -1;
    for (int attempt = 0; attempt < MAX_RETRIES; attempt++) {
        int sockfd = connect_to_server(host, port);
        if (sockfd < 0) {
            /* Connection refused — may also be transient; retry */
            if (attempt + 1 < MAX_RETRIES) {
                int delay_ms = (1 << attempt) * 500 + rand() % 500;
                LOG_WARN("connect failed, retry %d/%d in %d ms",
                         attempt + 1, MAX_RETRIES, delay_ms);
                usleep((useconds_t)delay_ms * 1000);
                continue;
            }
            LOG_ERR("connect failed after %d attempts", MAX_RETRIES);
            return 1;
        }

        if (delta_mode)
            ret = download_delta(sockfd, filename, output, output);
        else
            ret = download_file(sockfd, filename, output);

        close(sockfd);

        if (ret == 0)
            break;   /* success */

        if (ret == RET_SERVER_BUSY && attempt + 1 < MAX_RETRIES) {
            int delay_ms = (1 << attempt) * 500 + rand() % 500;
            LOG_WARN("server busy, retry %d/%d in %d ms",
                     attempt + 1, MAX_RETRIES, delay_ms);
            usleep((useconds_t)delay_ms * 1000);
            continue;
        }

        break;   /* non-retryable error */
    }

    if (ret < 0) {
        LOG_ERR("transfer failed");
        return 1;
    }
    return 0;
}
