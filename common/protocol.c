/*
 * protocol.c — Wire protocol implementation, CRC32, and I/O helpers
 */

#include "protocol.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <stdio.h>

/* Verbose flag — set to 1 by -v in server/client main */
int g_verbose = 0;

/* ================================================================
 * CRC32 — Self-contained implementation (no zlib dependency)
 *
 * Uses the standard CRC-32/ISO-HDLC polynomial (0xEDB88320).
 * ================================================================ */

static uint32_t crc32_table[256];
static int crc32_table_ready = 0;

void crc32_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            if (c & 1)
                c = 0xEDB88320 ^ (c >> 1);
            else
                c >>= 1;
        }
        crc32_table[i] = c;
    }
    crc32_table_ready = 1;
}

uint32_t crc32_update(uint32_t crc, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    crc = ~crc;
    for (size_t i = 0; i < len; i++)
        crc = crc32_table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint32_t crc32_file(const char *path)
{
    if (!crc32_table_ready)
        crc32_init();

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        LOG_ERR("crc32_file: cannot open '%s': %s", path, strerror(errno));
        return 0;
    }

    uint32_t crc = 0;
    uint8_t buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0)
        crc = crc32_update(crc, buf, n);

    fclose(fp);
    return crc;
}

/* ================================================================
 * Network I/O helpers — handle EINTR and partial transfers
 * ================================================================ */

ssize_t send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = write(fd, p + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            LOG_ERR("send_all: write failed: %s", strerror(errno));
            return -1;
        }
        if (n == 0) {
            LOG_ERR("send_all: unexpected write of 0 bytes");
            return -1;
        }
        sent += (size_t)n;
    }
    return (ssize_t)sent;
}

ssize_t recv_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t received = 0;

    while (received < len) {
        ssize_t n = read(fd, p + received, len - received);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                LOG_WARN("recv_all: timed out");
            else
                LOG_ERR("recv_all: read failed: %s", strerror(errno));
            return -1;
        }
        if (n == 0) {
            /* Peer closed connection */
            if (received == 0)
                return 0;  /* Clean disconnect at message boundary */
            LOG_ERR("recv_all: peer closed mid-transfer (%zu/%zu bytes)",
                    received, len);
            return -1;
        }
        received += (size_t)n;
    }
    return (ssize_t)received;
}

/* ================================================================
 * Message framing: [4B length][1B type][payload]
 *
 * 'length' is network byte order and equals 1 + payload_len
 * (the type byte is included in the length).
 * ================================================================ */

int send_msg(int fd, uint8_t type, const void *payload, uint32_t payload_len)
{
    uint32_t wire_len = 1 + payload_len;  /* type byte + payload */

    if (wire_len > MAX_MSG_SIZE) {
        LOG_ERR("send_msg: message too large (%u bytes)", wire_len);
        return -1;
    }

    /* Send length header */
    uint32_t net_len = htonl(wire_len);
    if (send_all(fd, &net_len, 4) < 0)
        return -1;

    /* Send type byte */
    if (send_all(fd, &type, 1) < 0)
        return -1;

    /* Send payload */
    if (payload_len > 0 && payload != NULL) {
        if (send_all(fd, payload, payload_len) < 0)
            return -1;
    }

    LOG_DEBUG("send_msg: type=0x%02x payload_len=%u", type, payload_len);
    return 0;
}

int recv_msg(int fd, struct message *msg)
{
    memset(msg, 0, sizeof(*msg));

    /* Read length header */
    uint32_t net_len;
    ssize_t n = recv_all(fd, &net_len, 4);
    if (n == 0)
        return -2;  /* Clean disconnect */
    if (n < 0)
        return -1;

    uint32_t wire_len = ntohl(net_len);
    if (wire_len < 1 || wire_len > MAX_MSG_SIZE) {
        LOG_ERR("recv_msg: invalid length %u", wire_len);
        return -1;
    }

    /* Read type byte */
    if (recv_all(fd, &msg->type, 1) < 0)
        return -1;

    /* Read payload */
    msg->payload_len = wire_len - 1;
    if (msg->payload_len > 0) {
        msg->payload = malloc(msg->payload_len);
        if (!msg->payload) {
            LOG_ERR("recv_msg: malloc(%u) failed", msg->payload_len);
            return -1;
        }
        if (recv_all(fd, msg->payload, msg->payload_len) < 0) {
            free(msg->payload);
            msg->payload = NULL;
            return -1;
        }
    }

    LOG_DEBUG("recv_msg: type=0x%02x payload_len=%u",
              msg->type, msg->payload_len);
    return 0;
}

void msg_free(struct message *msg)
{
    free(msg->payload);
    msg->payload = NULL;
    msg->payload_len = 0;
}

int send_error(int fd, const char *errmsg)
{
    uint16_t len = (uint16_t)strlen(errmsg);
    uint32_t payload_len = 2 + len;
    uint8_t *payload = malloc(payload_len);
    if (!payload)
        return -1;

    uint16_t net_len = htons(len);
    memcpy(payload, &net_len, 2);
    memcpy(payload + 2, errmsg, len);

    int ret = send_msg(fd, MSG_ERROR, payload, payload_len);
    free(payload);
    return ret;
}

/* ================================================================
 * Filename validation
 * ================================================================ */

int validate_filename(const char *name)
{
    if (!name || name[0] == '\0')
        return -1;

    size_t len = strlen(name);
    if (len > MAX_FILENAME)
        return -1;

    if (strstr(name, "..") != NULL)
        return -1;

    if (strchr(name, '/') != NULL || strchr(name, '\\') != NULL)
        return -1;

    /* Reject control characters */
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)name[i] < 0x20)
            return -1;
    }

    return 0;
}
