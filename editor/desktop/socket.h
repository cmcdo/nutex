/* Private loopback WebSocket. The editor sends one masked UTF-8 frame per
 * request, and receives binary page records. Reject unsupported framing. */
#include <netinet/tcp.h>

static int channel = -1;

static void disconnect_live(void) {
    if (channel >= 0) {
        close(channel);
        channel = -1;
    }
}

static void upgrade(int fd, const char *key) {
    if (!key || strlen(key) != 24) {
        return;
    }
    g_autofree char *challenge = g_strconcat(key, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", NULL);
    g_autoptr(GChecksum) hash = g_checksum_new(G_CHECKSUM_SHA1);
    g_checksum_update(hash, (guchar *)challenge, -1);
    guchar digest[20];
    gsize size = sizeof digest;
    g_checksum_get_digest(hash, digest, &size);
    g_autofree char *accept_key = g_base64_encode(digest, size);
    int on = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on) ||
        dprintf(fd,
                "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",
                accept_key) < 0) {
        return;
    }
    disconnect_live();
    channel = fcntl(fd, F_DUPFD_CLOEXEC, 3);
}

static bool receive(void *p, size_t n) {
    return recv(channel, p, n, MSG_WAITALL) == (ssize_t)n;
}

static char *request_frame(void) {
    guint8 head[2], mask[4];
    if (!receive(head, 2) || head[0] != 0x81 || !(head[1] & 128)) {
        return NULL;
    }
    guint64 len = head[1] & 127;
    if (len == 126) {
        guint16 n;
        if (!receive(&n, 2)) {
            return NULL;
        }
        len = GUINT16_FROM_BE(n);
    } else if (len == 127) {
        if (!receive(&len, 8)) {
            return NULL;
        }
        len = GUINT64_FROM_BE(len);
    }
    if (!len || len > LIMIT + 64 || !receive(mask, 4)) {
        return NULL;
    }
    g_autofree char *s = g_malloc(len + 1);
    if (!receive(s, len)) {
        return NULL;
    }
    for (size_t i = 0; i < len; i++) {
        s[i] ^= mask[i % 4];
    }
    s[len] = 0;
    if (!g_utf8_validate(s, len, NULL)) {
        return NULL;
    }
    return g_steal_pointer(&s);
}

static void frame(GString *msg) {
    if (channel < 0) {
        return;
    }
    guint8 h[10] = {0x82};
    size_t size = 2;
    if (msg->len < 126) {
        h[1] = msg->len;
    } else if (msg->len <= 65535) {
        h[1] = 126;
        guint16 n = GUINT16_TO_BE(msg->len);
        memcpy(h + 2, &n, 2);
        size = 4;
    } else {
        h[1] = 127;
        guint64 n = GUINT64_TO_BE(msg->len);
        memcpy(h + 2, &n, 8);
        size = 10;
    }
    if (send(channel, h, size, MSG_MORE) != (ssize_t)size) {
        disconnect_live();
        return;
    }
    for (size_t pos = 0; pos < msg->len;) {
        ssize_t n = send(channel, msg->str + pos, msg->len - pos, 0);
        if (n <= 0) {
            disconnect_live();
            return;
        }
        pos += n;
    }
}
