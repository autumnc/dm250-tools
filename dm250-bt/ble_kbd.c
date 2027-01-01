// BLE HID-over-GATT keyboard peripheral for the Pomera DM250's AP6236
// (BCM43438A1) combo chip. Talks raw HCI over /dev/ttyS0, loads the
// Broadcom patchram firmware from userspace, and implements the minimal
// LE controller host, SMP legacy pairing, ATT/GATT HID server and input
// capture in one process.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <linux/input.h>

#ifndef BLE_TTY_DEV
#define BLE_TTY_DEV "/dev/ttyS0"
#endif
#ifndef BLE_INPUT_DEV
#define BLE_INPUT_DEV "/dev/input/event0"
#endif
#ifndef BLE_FW_PATH
#define BLE_FW_PATH "/opt/etc/firmware/bcm43438a1.hcd"
#endif
#ifndef BLE_FW_PATH_ALT
#define BLE_FW_PATH_ALT "/opt/etc/firmware/BCM43438A1.hcd"
#endif
#ifndef BLE_BOND_PATH
#define BLE_BOND_PATH "/root/.pjournal-lvgl/settings/bt_bond"
#endif
#ifndef BLE_CCCD_PATH
#define BLE_CCCD_PATH "/root/.pjournal-lvgl/settings/bt_cccd"
#endif
#ifndef BLE_EXIT_SCRIPT
#define BLE_EXIT_SCRIPT "/usr/local/bin/bt-off"
#endif

static int g_debug = 0;
static const char *g_tty_dev = BLE_TTY_DEV;
static const char *g_input_dev = BLE_INPUT_DEV;

static void logmsg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "ble-kbd: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

#define DBG(...) do { if(g_debug) logmsg(__VA_ARGS__); } while(0)

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static void msleep(int ms) {
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while(nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static void rand_bytes(uint8_t *buf, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if(fd >= 0) {
        size_t got = 0;
        while(got < n) {
            ssize_t r = read(fd, buf + got, n - got);
            if(r > 0) got += (size_t)r;
            else if(r < 0 && errno == EINTR) continue;
            else break;
        }
        close(fd);
        if(got == n) return;
    }
    for(size_t i = 0; i < n; ++i) buf[i] = (uint8_t)(rand() ^ (int)(now_ms() >> (i & 7)));
}

/* ---------------- AES-128 ---------------- */

static const uint8_t aes_sbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static uint8_t aes_xtime(uint8_t x) {
    return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0));
}

static void aes_encrypt_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
    uint8_t rk[176];
    memcpy(rk, key, 16);
    uint8_t rcon = 1;
    for(int i = 16; i < 176; i += 4) {
        uint8_t t[4];
        memcpy(t, rk + i - 4, 4);
        if((i & 15) == 0) {
            uint8_t tmp = t[0];
            t[0] = aes_sbox[t[1]] ^ rcon;
            t[1] = aes_sbox[t[2]];
            t[2] = aes_sbox[t[3]];
            t[3] = aes_sbox[tmp];
            rcon = aes_xtime(rcon);
        }
        for(int j = 0; j < 4; ++j) rk[i + j] = rk[i - 16 + j] ^ t[j];
    }

    uint8_t s[16];
    for(int i = 0; i < 16; ++i) s[i] = in[i] ^ rk[i];
    for(int round = 1; round <= 10; ++round) {
        uint8_t t[16];
        for(int c = 0; c < 4; ++c)
            for(int r = 0; r < 4; ++r)
                t[4 * c + r] = aes_sbox[s[4 * ((c + r) & 3) + r]];
        if(round != 10) {
            for(int c = 0; c < 4; ++c) {
                uint8_t *col = t + 4 * c;
                uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
                uint8_t x0 = aes_xtime(a0), x1 = aes_xtime(a1);
                uint8_t x2 = aes_xtime(a2), x3 = aes_xtime(a3);
                col[0] = (uint8_t)(x0 ^ x1 ^ a1 ^ a2 ^ a3);
                col[1] = (uint8_t)(a0 ^ x1 ^ x2 ^ a2 ^ a3);
                col[2] = (uint8_t)(a0 ^ a1 ^ x2 ^ x3 ^ a3);
                col[3] = (uint8_t)(x0 ^ a0 ^ a1 ^ a2 ^ x3);
            }
        }
        for(int i = 0; i < 16; ++i) s[i] = t[i] ^ rk[round * 16 + i];
    }
    memcpy(out, s, 16);
}

/* ---------------- SMP crypto (legacy pairing, Just Works) ---------------- */

static void reverse_bytes(const uint8_t *in, uint8_t *out, int n) {
    for(int i = 0; i < n; ++i) out[n - 1 - i] = in[i];
}

#define SMP_AUTH_BONDING 0x01
#define SMP_CMD_PAIRING_REQ 0x01
#define SMP_CMD_PAIRING_RSP 0x02
#define SMP_CMD_PAIRING_CFM 0x03
#define SMP_CMD_PAIRING_RAND 0x04
#define SMP_CMD_PAIRING_FAIL 0x05
#define SMP_CMD_ENCRYPT_INFO 0x06
#define SMP_CMD_MASTER_IDENT 0x07
#define SMP_CMD_IDENT_INFO 0x08
#define SMP_CMD_IDENT_ADDR 0x09
#define SMP_CMD_SIGN_INFO 0x0a
#define SMP_CMD_SECURITY_REQ 0x0b

// preq/pres are the 7-byte confirmation inputs (code + 6 fields, no length).
// ia_le/ra_le are addresses in HCI little-endian (memory) order.
static void smp_c1(const uint8_t tk[16], const uint8_t r[16],
                   const uint8_t preq[7], const uint8_t pres[7],
                   uint8_t iat, const uint8_t ia_le[6],
                   uint8_t rat, const uint8_t ra_le[6],
                   uint8_t res[16]) {
    uint8_t p1[16], p2[16], tmp[16];
    memset(p1, 0, sizeof p1);
    reverse_bytes(pres, p1, 7);
    reverse_bytes(preq, p1 + 7, 7);
    p1[14] = rat;
    p1[15] = iat;
    memset(p2, 0, sizeof p2);
    reverse_bytes(ia_le, p2 + 4, 6);
    reverse_bytes(ra_le, p2 + 10, 6);
    for(int i = 0; i < 16; ++i) tmp[i] = r[i] ^ p1[i];
    aes_encrypt_block(tk, tmp, res);
    for(int i = 0; i < 16; ++i) res[i] ^= p2[i];
    aes_encrypt_block(tk, res, res);
}

// r1 = responder (slave) random, r2 = initiator (master) random, both in
// kernel internal (wire-reversed) byte order. Output is the STK byte array
// as passed to HCI LE LTK Reply.
static void smp_s1(const uint8_t tk[16], const uint8_t r1_internal[16],
                   const uint8_t r2_internal[16], uint8_t stk[16]) {
    uint8_t tmp[16], out[16];
    memcpy(tmp, r1_internal + 8, 8);
    memcpy(tmp + 8, r2_internal + 8, 8);
    aes_encrypt_block(tk, tmp, out);
    reverse_bytes(out, stk, 16);
}

/* ---------------- low-level tty / H4 ---------------- */

static int g_tty = -1;
static uint8_t g_h4buf[8192];
static int g_h4len = 0;
static int g_cmd_credits = 1;
static int g_acl_credits = 0;
static int g_le_mtu = 27;
static int g_le_pkts = 4;

static int tty_write_all(const uint8_t *buf, int len) {
    int off = 0;
    uint64_t deadline = now_ms() + 2000;
    while(off < len) {
        ssize_t w = write(g_tty, buf + off, (size_t)(len - off));
        if(w > 0) {
            off += (int)w;
            continue;
        }
        if(w < 0 && errno == EINTR) continue;
        if(w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
            if(rem <= 0) return -1;
            struct pollfd p = {g_tty, POLLOUT, 0};
            poll(&p, 1, rem > 100 ? 100 : rem);
            continue;
        }
        logmsg("tty write failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static int tty_open(void) {
    int fd = open(g_tty_dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if(fd < 0) {
        logmsg("open %s failed: %s", g_tty_dev, strerror(errno));
        return -1;
    }
    struct termios tio;
    memset(&tio, 0, sizeof tio);
    if(tcgetattr(fd, &tio) < 0) {
        logmsg("tcgetattr failed: %s", strerror(errno));
    }
    cfmakeraw(&tio);
    tio.c_cflag &= ~CRTSCTS;
    tio.c_cflag |= CLOCAL | CREAD;
    tio.c_cflag &= ~(CSIZE | PARENB);
    tio.c_cflag |= CS8;
    cfsetispeed(&tio, B115200);
    cfsetospeed(&tio, B115200);
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    if(tcsetattr(fd, TCSANOW, &tio) < 0)
        logmsg("tcsetattr failed: %s", strerror(errno));
    tcflush(fd, TCIOFLUSH);
    return fd;
}

static int h4_read_nonblock(void) {
    if(g_h4len >= (int)sizeof g_h4buf) return 0;
    ssize_t n = read(g_tty, g_h4buf + g_h4len, sizeof(g_h4buf) - (size_t)g_h4len);
    if(n > 0) {
        g_h4len += (int)n;
        return (int)n;
    }
    // VMIN=0 + O_NONBLOCK: read() returns 0 when no data is queued.
    if(n == 0) return 0;
    if(errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        return 0;
    return -1;
}

// Extract one packet from g_h4buf. Returns 1 with type and payload (without
// the H4 type byte), 0 if more data is needed, -1 on read error/timeout.
// If timeout_ms > 0, waits (poll + read) until a packet arrives or deadline.
static int h4_take_packet(uint8_t *out, int outcap, int *ptype, int timeout_ms) {
    uint64_t deadline = now_ms() + (timeout_ms > 0 ? (uint64_t)timeout_ms : 0);
    for(;;) {
        if(g_h4len > 0) {
            uint8_t type = g_h4buf[0];
            int hdr = 0, total = 0;
            if(type == 0x04 || type == 0x01) {
                if(g_h4len >= 3) {
                    int plen = g_h4buf[2];
                    hdr = 3;
                    total = 3 + plen;
                }
            } else if(type == 0x02) {
                if(g_h4len >= 5) {
                    int dlen = g_h4buf[3] | (g_h4buf[4] << 8);
                    hdr = 5;
                    total = 5 + dlen;
                }
            } else if(type == 0x03) {
                if(g_h4len >= 4) {
                    int dlen = g_h4buf[3];
                    hdr = 4;
                    total = 4 + dlen;
                }
            } else {
                DBG("h4 junk byte 0x%02x", type);
                memmove(g_h4buf, g_h4buf + 1, (size_t)(g_h4len - 1));
                g_h4len--;
                continue;
            }
            if(total > 0 && g_h4len >= total) {
                int plen = total - 1;
                if(plen > outcap) plen = outcap;
                memcpy(out, g_h4buf + 1, (size_t)plen);
                *ptype = type;
                memmove(g_h4buf, g_h4buf + total, (size_t)(g_h4len - total));
                g_h4len -= total;
                return 1;
            }
            (void)hdr;
        }
        if(timeout_ms == 0) return 0;
        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if(rem <= 0) return -1;
        struct pollfd p = {g_tty, POLLIN, 0};
        int pr = poll(&p, 1, rem);
        if(pr <= 0) {
            if(pr < 0 && errno == EINTR) continue;
            return -1;
        }
        if(p.revents & (POLLIN | POLLHUP | POLLERR)) {
            if(h4_read_nonblock() < 0) return -1;
        }
    }
}

// Synchronous HCI command used during bringup. Returns number of return
// parameters copied to ret (>=0), or negative on timeout/error.
static int cmd_sync(uint16_t opcode, const uint8_t *params, uint8_t plen,
                    uint8_t *ret, int retcap, int timeout_ms) {
    uint8_t pkt[300];
    pkt[0] = 0x01;
    pkt[1] = (uint8_t)(opcode & 0xff);
    pkt[2] = (uint8_t)(opcode >> 8);
    pkt[3] = plen;
    if(plen) memcpy(pkt + 4, params, plen);
    if(tty_write_all(pkt, 4 + plen) < 0) return -1;

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    uint8_t out[1024];
    int type;
    for(;;) {
        int rem = (int)(deadline > now_ms() ? deadline - now_ms() : 0);
        if(rem <= 0) return -2;
        int r = h4_take_packet(out, sizeof out, &type, rem);
        if(r <= 0) return -3;
        if(type == 0x04 && out[0] == 0x0e) {
            int elen = out[1];
            if(elen >= 3) {
                uint8_t ncmd = out[2];
                uint16_t op = (uint16_t)(out[3] | (out[4] << 8));
                if(op == opcode) {
                    g_cmd_credits = ncmd;
                    int rlen = elen - 3;
                    if(ret && retcap > 0) {
                        if(rlen > retcap) rlen = retcap;
                        if(rlen > 0) memcpy(ret, out + 5, (size_t)rlen);
                    }
                    return rlen;
                }
            }
        } else if(type == 0x04 && out[0] == 0x0f) {
            int elen = out[1];
            if(elen >= 4) {
                uint8_t status = out[2];
                uint8_t ncmd = out[3];
                uint16_t op = (uint16_t)(out[4] | (out[5] << 8));
                if(op == opcode) {
                    g_cmd_credits = ncmd;
                    if(ret && retcap > 0) ret[0] = status;
                    return 1;
                }
            }
        } else if(type == 0x04) {
            DBG("init event 0x%02x len %d", out[0], out[1]);
        }
    }
}

/* ---------------- runtime command / ACL queues ---------------- */

#define CMDQ_SIZE 16
static struct {
    uint8_t data[300];
    int len;
} g_cmdq[CMDQ_SIZE];
static int g_cmdq_head = 0, g_cmdq_tail = 0, g_cmdq_count = 0;

static void pump_cmds(void) {
    while(g_cmd_credits > 0 && g_cmdq_count > 0) {
        int idx = g_cmdq_head;
        if(tty_write_all(g_cmdq[idx].data, g_cmdq[idx].len) < 0) {
            logmsg("cmd write failed, dropping");
        } else {
            g_cmd_credits--;
        }
        g_cmdq_head = (g_cmdq_head + 1) % CMDQ_SIZE;
        g_cmdq_count--;
    }
}

static void cmd_enqueue(uint16_t opcode, const uint8_t *params, uint8_t plen) {
    if(g_cmdq_count >= CMDQ_SIZE) {
        logmsg("cmd queue full, dropping opcode 0x%04x", opcode);
        return;
    }
    int idx = g_cmdq_tail;
    uint8_t *d = g_cmdq[idx].data;
    d[0] = 0x01;
    d[1] = (uint8_t)(opcode & 0xff);
    d[2] = (uint8_t)(opcode >> 8);
    d[3] = plen;
    if(plen) memcpy(d + 4, params, plen);
    g_cmdq[idx].len = 4 + plen;
    g_cmdq_tail = (g_cmdq_tail + 1) % CMDQ_SIZE;
    g_cmdq_count++;
    pump_cmds();
}

#define ACLQ_SIZE 64
static struct {
    uint8_t data[600];
    int len;
} g_aclq[ACLQ_SIZE];
static int g_aclq_head = 0, g_aclq_tail = 0, g_aclq_count = 0;

static void pump_acl(void) {
    while(g_acl_credits > 0 && g_aclq_count > 0) {
        int idx = g_aclq_head;
        if(tty_write_all(g_aclq[idx].data, g_aclq[idx].len) < 0) {
            logmsg("acl write failed, dropping");
        } else {
            g_acl_credits--;
        }
        g_aclq_head = (g_aclq_head + 1) % ACLQ_SIZE;
        g_aclq_count--;
    }
}

static void aclq_push(const uint8_t *h4pkt, int len) {
    if(g_aclq_count >= ACLQ_SIZE) {
        logmsg("acl queue full, dropping");
        return;
    }
    int idx = g_aclq_tail;
    if(len > (int)sizeof g_aclq[idx].data) len = (int)sizeof g_aclq[idx].data;
    memcpy(g_aclq[idx].data, h4pkt, (size_t)len);
    g_aclq[idx].len = len;
    g_aclq_tail = (g_aclq_tail + 1) % ACLQ_SIZE;
    g_aclq_count++;
    pump_acl();
}

static void aclq_clear(void) {
    g_aclq_head = g_aclq_tail = g_aclq_count = 0;
}

static uint16_t g_conn_handle = 0;
static int g_connected = 0;
static uint8_t g_l2_rx[2048];
static int g_l2_len = 0;

static void l2cap_send(uint16_t cid, const uint8_t *payload, int plen) {
    if(!g_connected) return;
    DBG("l2cap tx cid=0x%04x len=%d credits=%d", cid, plen, g_acl_credits);
    uint8_t frame[520];
    int total = 4 + plen;
    if(total > (int)sizeof frame) {
        logmsg("l2cap send too big %d", total);
        return;
    }
    frame[0] = (uint8_t)(plen & 0xff);
    frame[1] = (uint8_t)((plen >> 8) & 0xff);
    frame[2] = (uint8_t)(cid & 0xff);
    frame[3] = (uint8_t)(cid >> 8);
    memcpy(frame + 4, payload, (size_t)plen);

    int chunk = g_le_mtu > 4 ? g_le_mtu : 27;
    if(chunk > 251) chunk = 251;
    int off = 0;
    int first = 1;
    while(off < total) {
        int dlen = total - off;
        if(dlen > chunk) dlen = chunk;
        uint8_t pkt[600];
        uint16_t hflags = (uint16_t)((g_conn_handle & 0x0fff) | (first ? 0x2000 : 0x1000));
        pkt[0] = 0x02;
        pkt[1] = (uint8_t)(hflags & 0xff);
        pkt[2] = (uint8_t)(hflags >> 8);
        pkt[3] = (uint8_t)(dlen & 0xff);
        pkt[4] = (uint8_t)((dlen >> 8) & 0xff);
        memcpy(pkt + 5, frame + off, (size_t)dlen);
        aclq_push(pkt, 5 + dlen);
        off += dlen;
        first = 0;
    }
}

/* ---------------- addresses and bond ---------------- */

static uint8_t g_our_addr_le[6];       // HCI memory order (last display octet first)
static uint8_t g_peer_addr_le[6];
static uint8_t g_peer_addr_type = 0;

static int parse_mac_display(const char *s, uint8_t out[6]) {
    unsigned int v[6];
    if(sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
        return -1;
    for(int i = 0; i < 6; ++i) out[i] = (uint8_t)v[i];
    return 0;
}

static void mac_to_str(const uint8_t display[6], char out[18]) {
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
             display[0], display[1], display[2], display[3], display[4], display[5]);
}

static void derive_our_addr(void) {
    uint8_t wlan_display[6] = {0x9c, 0xb8, 0xb4, 0xf2, 0x6c, 0xf2};
    uint8_t tmp[32] = {0};
    int fd = open("/sys/class/net/wlan0/address", O_RDONLY | O_CLOEXEC);
    if(fd >= 0) {
        ssize_t n = read(fd, tmp, sizeof(tmp) - 1);
        close(fd);
        if(n > 0) {
            tmp[n] = 0;
            for(int i = 0; i < (int)n; ++i)
                if(tmp[i] == '\n' || tmp[i] == '\r' || tmp[i] == ' ') tmp[i] = 0;
            parse_mac_display((char *)tmp, wlan_display);
        }
    }
    uint8_t bt_display[6];
    memcpy(bt_display, wlan_display, 6);
    bt_display[5] = (uint8_t)(bt_display[5] + 1);
    reverse_bytes(bt_display, g_our_addr_le, 6);
    char s[18];
    mac_to_str(bt_display, s);
    logmsg("our BT address %s", s);
}

struct bond_info {
    int valid;
    uint8_t addr_le[6];
    uint8_t ltk[16];
    uint8_t ediv[2];
    uint8_t rand[8];
};
static struct bond_info g_bond;

static void bond_load(void) {
    memset(&g_bond, 0, sizeof g_bond);
    int fd = open(BLE_BOND_PATH, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return;
    uint8_t buf[4 + 6 + 16 + 2 + 8];
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    if(n != (ssize_t)sizeof buf) return;
    if(memcmp(buf, "BTBD", 4) != 0) return;
    memcpy(g_bond.addr_le, buf + 4, 6);
    memcpy(g_bond.ltk, buf + 10, 16);
    memcpy(g_bond.ediv, buf + 26, 2);
    memcpy(g_bond.rand, buf + 28, 8);
    g_bond.valid = 1;
    logmsg("loaded bond");
}

static void bond_save(const uint8_t addr_le[6], const uint8_t ltk[16],
                      const uint8_t ediv[2], const uint8_t rand[8]) {
    memcpy(g_bond.addr_le, addr_le, 6);
    memcpy(g_bond.ltk, ltk, 16);
    memcpy(g_bond.ediv, ediv, 2);
    memcpy(g_bond.rand, rand, 8);
    g_bond.valid = 1;
    unlink(BLE_CCCD_PATH);
    uint8_t buf[4 + 6 + 16 + 2 + 8];
    memcpy(buf, "BTBD", 4);
    memcpy(buf + 4, g_bond.addr_le, 6);
    memcpy(buf + 10, g_bond.ltk, 16);
    memcpy(buf + 26, g_bond.ediv, 2);
    memcpy(buf + 28, g_bond.rand, 8);
    int fd = open(BLE_BOND_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if(fd < 0) {
        logmsg("save bond failed: %s", strerror(errno));
        return;
    }
    ssize_t w = write(fd, buf, sizeof buf);
    close(fd);
    (void)w;
    logmsg("bond saved");
}

static void bond_clear(void) {
    if(!g_bond.valid) return;
    memset(&g_bond, 0, sizeof g_bond);
    unlink(BLE_BOND_PATH);
    unlink(BLE_CCCD_PATH);
    logmsg("bond cleared");
}

/* ---------------- ATT/GATT database ---------------- */

#define ATT_MTU 23

static uint8_t val_dev_name[] = "Pomera DM250";
static uint8_t val_appearance[] = {0xc1, 0x03};
static uint8_t val_ppcp[] = {0x06, 0x00, 0x0c, 0x00, 0x00, 0x00, 0xf4, 0x01};
static uint8_t val_svc_gap[] = {0x00, 0x18};
static uint8_t val_svc_gatt[] = {0x01, 0x18};
static uint8_t val_svc_devinfo[] = {0x0a, 0x18};
static uint8_t val_svc_hid[] = {0x12, 0x18};
static uint8_t val_manufacturer[] = "Pomera";
static uint8_t val_model[] = "DM250";
static uint8_t val_hid_info[] = {0x11, 0x01, 0x00, 0x02};
static uint8_t val_service_changed[] = {0x00, 0x00, 0x00, 0x00};
static uint8_t val_hid_cp[1] = {0x00};
static uint8_t val_proto_mode[1] = {0x01};
static uint8_t val_boot_input[8] = {0};
static uint8_t val_input_report[8] = {0};
static uint8_t val_boot_output[1] = {0};
static uint8_t val_output_report[1] = {0};
static uint8_t val_cccd_svc_changed[2] = {0, 0};
static uint8_t val_cccd_boot[2] = {0, 0};
static uint8_t val_cccd_report[2] = {0, 0};
static uint8_t val_report_ref_in[] = {0x01, 0x01};
static uint8_t val_report_ref_out[] = {0x01, 0x02};

static const uint8_t report_map[] = {
    0x05, 0x01,       // Usage Page (Generic Desktop)
    0x09, 0x06,       // Usage (Keyboard)
    0xa1, 0x01,       // Collection (Application)
    0x85, 0x01,       //   Report ID (1)
    0x05, 0x07,       //   Usage Page (Key Codes)
    0x19, 0xe0,       //   Usage Minimum (224)
    0x29, 0xe7,       //   Usage Maximum (231)
    0x15, 0x00,       //   Logical Minimum (0)
    0x25, 0x01,       //   Logical Maximum (1)
    0x75, 0x01,       //   Report Size (1)
    0x95, 0x08,       //   Report Count (8)
    0x81, 0x02,       //   Input (Data, Variable, Absolute) modifier byte
    0x95, 0x01,       //   Report Count (1)
    0x75, 0x08,       //   Report Size (8)
    0x81, 0x01,       //   Input (Constant) reserved byte
    0x95, 0x06,       //   Report Count (6)
    0x75, 0x08,       //   Report Size (8)
    0x15, 0x00,       //   Logical Minimum (0)
    0x26, 0x8c, 0x00, //   Logical Maximum (140)
    0x05, 0x07,       //   Usage Page (Key Codes)
    0x19, 0x00,       //   Usage Minimum (0)
    0x29, 0x8c,       //   Usage Maximum (140)
    0x81, 0x00,       //   Input (Data, Array) 6 keys
    0x05, 0x08,       //   Usage Page (LEDs)
    0x19, 0x01,       //   Usage Minimum (1)
    0x29, 0x05,       //   Usage Maximum (5)
    0x95, 0x05,       //   Report Count (5)
    0x75, 0x01,       //   Report Size (1)
    0x91, 0x02,       //   Output (Data, Variable, Absolute)
    0x95, 0x01,       //   Report Count (1)
    0x75, 0x03,       //   Report Size (3)
    0x91, 0x01,       //   Output (Constant) padding
    0xc0,             // End Collection
};

static uint8_t cd_name[] = {0x02, 0x03, 0x00, 0x00, 0x2a};
static uint8_t cd_appearance[] = {0x02, 0x05, 0x00, 0x01, 0x2a};
static uint8_t cd_ppcp[] = {0x02, 0x07, 0x00, 0x04, 0x2a};
static uint8_t cd_svc_changed[] = {0x20, 0x0a, 0x00, 0x05, 0x2a};
static uint8_t cd_manufacturer[] = {0x02, 0x0e, 0x00, 0x29, 0x2a};
static uint8_t cd_model[] = {0x02, 0x10, 0x00, 0x24, 0x2a};
static uint8_t cd_hid_info[] = {0x02, 0x13, 0x00, 0x4a, 0x2a};
static uint8_t cd_report_map[] = {0x02, 0x15, 0x00, 0x4b, 0x2a};
static uint8_t cd_hid_cp[] = {0x04, 0x17, 0x00, 0x4c, 0x2a};
static uint8_t cd_proto_mode[] = {0x06, 0x19, 0x00, 0x4e, 0x2a};
static uint8_t cd_boot_input[] = {0x12, 0x1b, 0x00, 0x22, 0x2a};
static uint8_t cd_boot_output[] = {0x0e, 0x1e, 0x00, 0x32, 0x2a};
static uint8_t cd_report_input[] = {0x12, 0x20, 0x00, 0x4d, 0x2a};
static uint8_t cd_report_output[] = {0x0e, 0x24, 0x00, 0x4d, 0x2a};

struct att_attr {
    uint16_t handle;
    uint16_t uuid;
    uint8_t *val;
    uint16_t len;
    uint8_t writable;
};

static struct att_attr g_attrs[] = {
    {1,  0x2800, val_svc_gap,          2,  0},
    {2,  0x2803, cd_name,              5,  0},
    {3,  0x2a00, val_dev_name,         (uint16_t)(sizeof(val_dev_name) - 1), 0},
    {4,  0x2803, cd_appearance,        5,  0},
    {5,  0x2a01, val_appearance,       2,  0},
    {6,  0x2803, cd_ppcp,              5,  0},
    {7,  0x2a04, val_ppcp,             8,  0},
    {8,  0x2800, val_svc_gatt,         2,  0},
    {9,  0x2803, cd_svc_changed,       5,  0},
    {10, 0x2a05, val_service_changed,  4,  0},
    {11, 0x2902, val_cccd_svc_changed, 2,  1},
    {12, 0x2800, val_svc_devinfo,      2,  0},
    {13, 0x2803, cd_manufacturer,      5,  0},
    {14, 0x2a29, val_manufacturer,     (uint16_t)(sizeof(val_manufacturer) - 1), 0},
    {15, 0x2803, cd_model,             5,  0},
    {16, 0x2a24, val_model,            (uint16_t)(sizeof(val_model) - 1), 0},
    {17, 0x2800, val_svc_hid,          2,  0},
    {18, 0x2803, cd_hid_info,          5,  0},
    {19, 0x2a4a, val_hid_info,         4,  0},
    {20, 0x2803, cd_report_map,        5,  0},
    {21, 0x2a4b, (uint8_t *)report_map, (uint16_t)sizeof(report_map), 0},
    {22, 0x2803, cd_hid_cp,            5,  0},
    {23, 0x2a4c, val_hid_cp,           1,  1},
    {24, 0x2803, cd_proto_mode,        5,  0},
    {25, 0x2a4e, val_proto_mode,       1,  1},
    {26, 0x2803, cd_boot_input,        5,  0},
    {27, 0x2a22, val_boot_input,       8,  0},
    {28, 0x2902, val_cccd_boot,        2,  1},
    {29, 0x2803, cd_boot_output,       5,  0},
    {30, 0x2a32, val_boot_output,      1,  1},
    {31, 0x2803, cd_report_input,      5,  0},
    {32, 0x2a4d, val_input_report,     8,  0},
    {33, 0x2902, val_cccd_report,      2,  1},
    {34, 0x2908, val_report_ref_in,    2,  0},
    {35, 0x2803, cd_report_output,     5,  0},
    {36, 0x2a4d, val_output_report,    1,  1},
    {37, 0x2908, val_report_ref_out,   2,  0},
};
#define NUM_ATTRS ((int)(sizeof(g_attrs) / sizeof(g_attrs[0])))
#define LAST_HANDLE 37

static struct att_attr *attr_find(uint16_t handle) {
    for(int i = 0; i < NUM_ATTRS; ++i)
        if(g_attrs[i].handle == handle) return &g_attrs[i];
    return NULL;
}

static uint16_t service_end_handle(uint16_t start_handle) {
    uint16_t end = LAST_HANDLE;
    for(int i = 0; i < NUM_ATTRS; ++i) {
        if(g_attrs[i].uuid == 0x2800 && g_attrs[i].handle > start_handle) {
            end = (uint16_t)(g_attrs[i].handle - 1);
            break;
        }
    }
    return end;
}

static void att_send(const uint8_t *data, int len) {
    l2cap_send(0x0004, data, len);
}

static void att_error(uint8_t req_op, uint16_t handle, uint8_t code) {
    uint8_t r[5] = {0x01, req_op, (uint8_t)(handle & 0xff), (uint8_t)(handle >> 8), code};
    att_send(r, 5);
}

static void log_hex(const char *tag, const uint8_t *d, int n);

static void cccd_save(void) {
    uint8_t b[2] = {val_cccd_boot[0], val_cccd_report[0]};
    int fd = open(BLE_CCCD_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if(fd < 0) return;
    ssize_t w = write(fd, b, sizeof b);
    close(fd);
    (void)w;
}

static void cccd_load(void) {
    uint8_t b[2];
    int fd = open(BLE_CCCD_PATH, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return;
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    if(n != (ssize_t)sizeof b) return;
    val_cccd_boot[0] = b[0];
    val_cccd_boot[1] = 0;
    val_cccd_report[0] = b[1];
    val_cccd_report[1] = 0;
    logmsg("restored cccd boot=0x%02x report=0x%02x", b[0], b[1]);
}

static void notify_report_now(uint16_t val_handle, const uint8_t *rep, int rlen) {
    if(!g_connected) return;
    uint8_t p[12];
    p[0] = 0x1b;
    p[1] = (uint8_t)(val_handle & 0xff);
    p[2] = (uint8_t)(val_handle >> 8);
    memcpy(p + 3, rep, (size_t)rlen);
    log_hex("notify", p, 3 + rlen);
    att_send(p, 3 + rlen);
}

static int attr_store(struct att_attr *a, const uint8_t *val, int vlen) {
    if(a->handle == 11 || a->handle == 28 || a->handle == 33) {
        if(vlen < 1) return 0;
        a->val[0] = val[0];
        if(a->len > 1) a->val[1] = vlen > 1 ? val[1] : 0;
        logmsg("cccd write h=%u val=0x%04x", a->handle,
               (unsigned)(a->val[0] | (a->len > 1 ? (a->val[1] << 8) : 0)));
        if(a->handle == 28 || a->handle == 33) cccd_save();
        if(a->handle == 28 && (a->val[0] & 0x01)) return 1;
        if(a->handle == 33 && (a->val[0] & 0x01)) return 1;
        return 0;
    }
    if(vlen < 1) return 0;
    uint8_t b = val[0];
    if(a->handle == 23) {
        a->val[0] = b;
        DBG("hid control point %u", b);
    } else if(a->handle == 25) {
        if(b > 1) return 0;
        a->val[0] = b;
        logmsg("protocol mode %u (%s)", b, b == 0 ? "boot" : "report");
    } else if(a->handle == 30 || a->handle == 36) {
        a->val[0] = b;
        DBG("led state 0x%02x", b);
    }
    return 0;
}

static void attr_after_write(struct att_attr *a) {
    if(a->handle == 28 && (val_cccd_boot[0] & 0x01))
        notify_report_now(27, val_boot_input, 8);
    if(a->handle == 33 && (val_cccd_report[0] & 0x01))
        notify_report_now(32, val_input_report, 8);
}

static void att_handle(const uint8_t *p, int len) {
    if(len < 1) return;
    uint8_t op = p[0];
    switch(op) {
    case 0x04:
        if(len >= 5) DBG("att find info 0x%04x-0x%04x",
            p[1] | (p[2] << 8), p[3] | (p[4] << 8));
        break;
    case 0x06:
        if(len >= 7) DBG("att find type 0x%04x-0x%04x type=0x%04x",
            p[1] | (p[2] << 8), p[3] | (p[4] << 8), p[5] | (p[6] << 8));
        break;
    case 0x08:
        if(len >= 7) DBG("att read type 0x%04x-0x%04x type=0x%04x",
            p[1] | (p[2] << 8), p[3] | (p[4] << 8), p[5] | (p[6] << 8));
        break;
    case 0x0a:
        if(len >= 3) DBG("att read h=0x%04x", p[1] | (p[2] << 8));
        break;
    case 0x0c:
        if(len >= 5) DBG("att blob h=0x%04x off=%u",
            p[1] | (p[2] << 8), p[3] | (p[4] << 8));
        break;
    case 0x10:
        if(len >= 7) DBG("att group 0x%04x-0x%04x type=0x%04x",
            p[1] | (p[2] << 8), p[3] | (p[4] << 8), p[5] | (p[6] << 8));
        break;
    case 0x12:
    case 0x52:
        if(len >= 3) DBG("att %s h=0x%04x vlen=%d", op == 0x12 ? "write" : "writecmd",
            p[1] | (p[2] << 8), len - 3);
        break;
    default:
        DBG("att op 0x%02x len %d", op, len);
        break;
    }
    switch(op) {
    case 0x02: { // Exchange MTU Request
        if(len < 3) { att_error(op, 0, 0x04); break; }
        uint8_t r[3] = {0x03, ATT_MTU & 0xff, (ATT_MTU >> 8) & 0xff};
        att_send(r, 3);
        break;
    }
    case 0x04: { // Find Information
        if(len < 5) { att_error(op, 0, 0x04); break; }
        uint16_t start = (uint16_t)(p[1] | (p[2] << 8));
        uint16_t end = (uint16_t)(p[3] | (p[4] << 8));
        if(start < 1 || start > end) {
            att_error(op, start, 0x01);
            break;
        }
        uint8_t r[ATT_MTU];
        int n = 2;
        r[0] = 0x05;
        r[1] = 0x01; // 16-bit UUIDs
        int cnt = 0;
        for(int i = 0; i < NUM_ATTRS; ++i) {
            struct att_attr *a = &g_attrs[i];
            if(a->handle < start || a->handle > end) continue;
            if(n + 4 > ATT_MTU) break;
            r[n++] = (uint8_t)(a->handle & 0xff);
            r[n++] = (uint8_t)(a->handle >> 8);
            r[n++] = (uint8_t)(a->uuid & 0xff);
            r[n++] = (uint8_t)(a->uuid >> 8);
            cnt++;
        }
        if(cnt == 0) att_error(op, start, 0x0a);
        else att_send(r, n);
        break;
    }
    case 0x06: { // Find By Type Value
        if(len < 7) { att_error(op, 0, 0x04); break; }
        uint16_t start = (uint16_t)(p[1] | (p[2] << 8));
        uint16_t end = (uint16_t)(p[3] | (p[4] << 8));
        uint16_t type = (uint16_t)(p[5] | (p[6] << 8));
        const uint8_t *val = p + 7;
        int vlen = len - 7;
        if(start < 1 || start > end) {
            att_error(op, start, 0x01);
            break;
        }
        uint8_t r[ATT_MTU];
        int n = 1;
        r[0] = 0x07;
        int cnt = 0;
        for(int i = 0; i < NUM_ATTRS; ++i) {
            struct att_attr *a = &g_attrs[i];
            if(a->handle < start || a->handle > end) continue;
            if(a->uuid != type) continue;
            if(a->len < vlen || memcmp(a->val, val, (size_t)vlen) != 0) continue;
            if(n + 4 > ATT_MTU) break;
            uint16_t grp_end = (a->uuid == 0x2800) ? service_end_handle(a->handle) : a->handle;
            r[n++] = (uint8_t)(a->handle & 0xff);
            r[n++] = (uint8_t)(a->handle >> 8);
            r[n++] = (uint8_t)(grp_end & 0xff);
            r[n++] = (uint8_t)(grp_end >> 8);
            cnt++;
        }
        if(cnt == 0) att_error(op, start, 0x0a);
        else att_send(r, n);
        break;
    }
    case 0x08: { // Read By Type
        if(len < 7) { att_error(op, 0, 0x04); break; }
        uint16_t start = (uint16_t)(p[1] | (p[2] << 8));
        uint16_t end = (uint16_t)(p[3] | (p[4] << 8));
        uint16_t type = (uint16_t)(p[5] | (p[6] << 8));
        if(start < 1 || start > end) {
            att_error(op, start, 0x01);
            break;
        }
        if(len != 7) { att_error(op, start, 0x0a); break; } // no 128-bit UUIDs
        uint8_t r[ATT_MTU];
        int n = 2;
        r[0] = 0x09;
        int entry_len = 0;
        int cnt = 0;
        for(int i = 0; i < NUM_ATTRS; ++i) {
            struct att_attr *a = &g_attrs[i];
            if(a->handle < start || a->handle > end) continue;
            if(a->uuid != type) continue;
            int el = 2 + a->len;
            if(entry_len == 0) {
                if(2 + el > ATT_MTU) {
                    att_error(op, a->handle, 0x0b);
                    return;
                }
                entry_len = el;
                r[1] = (uint8_t)el;
            }
            if(el != entry_len) continue;
            if(n + el > ATT_MTU) break;
            r[n++] = (uint8_t)(a->handle & 0xff);
            r[n++] = (uint8_t)(a->handle >> 8);
            memcpy(r + n, a->val, a->len);
            n += a->len;
            cnt++;
        }
        if(cnt == 0) att_error(op, start, 0x0a);
        else att_send(r, n);
        break;
    }
    case 0x0a: { // Read Request
        if(len < 3) { att_error(op, 0, 0x04); break; }
        uint16_t handle = (uint16_t)(p[1] | (p[2] << 8));
        struct att_attr *a = attr_find(handle);
        if(!a) { att_error(op, handle, 0x01); break; }
        int max = ATT_MTU - 1;
        int vlen = a->len > max ? max : a->len;
        uint8_t r[ATT_MTU];
        r[0] = 0x0b;
        memcpy(r + 1, a->val, (size_t)vlen);
        att_send(r, 1 + vlen);
        break;
    }
    case 0x0c: { // Read Blob
        if(len < 5) { att_error(op, 0, 0x04); break; }
        uint16_t handle = (uint16_t)(p[1] | (p[2] << 8));
        uint16_t offset = (uint16_t)(p[3] | (p[4] << 8));
        struct att_attr *a = attr_find(handle);
        if(!a) { att_error(op, handle, 0x01); break; }
        if(offset > a->len) { att_error(op, handle, 0x07); break; }
        int max = ATT_MTU - 1;
        int vlen = a->len - offset;
        if(vlen > max) vlen = max;
        uint8_t r[ATT_MTU];
        r[0] = 0x0d;
        if(vlen > 0) memcpy(r + 1, a->val + offset, (size_t)vlen);
        att_send(r, 1 + vlen);
        break;
    }
    case 0x10: { // Read By Group Type
        if(len < 7) { att_error(op, 0, 0x04); break; }
        uint16_t start = (uint16_t)(p[1] | (p[2] << 8));
        uint16_t end = (uint16_t)(p[3] | (p[4] << 8));
        uint16_t gtype = (uint16_t)(p[5] | (p[6] << 8));
        if(start < 1 || start > end) {
            att_error(op, start, 0x01);
            break;
        }
        if(gtype != 0x2800 && gtype != 0x2801) {
            att_error(op, start, 0x10);
            break;
        }
        uint8_t r[ATT_MTU];
        int n = 2;
        r[0] = 0x11;
        r[1] = 6;
        int cnt = 0;
        if(gtype == 0x2800) {
            for(int i = 0; i < NUM_ATTRS; ++i) {
                struct att_attr *a = &g_attrs[i];
                if(a->handle < start || a->handle > end) continue;
                if(a->uuid != 0x2800) continue;
                if(n + 6 > ATT_MTU) break;
                uint16_t ge = service_end_handle(a->handle);
                r[n++] = (uint8_t)(a->handle & 0xff);
                r[n++] = (uint8_t)(a->handle >> 8);
                r[n++] = (uint8_t)(ge & 0xff);
                r[n++] = (uint8_t)(ge >> 8);
                r[n++] = a->val[0];
                r[n++] = a->val[1];
                cnt++;
            }
        }
        if(cnt == 0) att_error(op, start, 0x0a);
        else att_send(r, n);
        break;
    }
    case 0x12: { // Write Request
        if(len < 3) { att_error(op, 0, 0x04); break; }
        uint16_t handle = (uint16_t)(p[1] | (p[2] << 8));
        struct att_attr *a = attr_find(handle);
        if(!a) { att_error(op, handle, 0x01); break; }
        if(!a->writable) { att_error(op, handle, 0x03); break; }
        int notify = attr_store(a, p + 3, len - 3);
        uint8_t resp[1] = {0x13};
        att_send(resp, 1);
        if(notify) attr_after_write(a);
        break;
    }
    case 0x52: { // Write Command
        if(len < 3) break;
        uint16_t handle = (uint16_t)(p[1] | (p[2] << 8));
        struct att_attr *a = attr_find(handle);
        if(!a || !a->writable) break;
        int notify = attr_store(a, p + 3, len - 3);
        if(notify) attr_after_write(a);
        break;
    }
    case 0x1d: // Handle Value Confirmation
        break;
    default:
        att_error(op, 0, 0x06);
        break;
    }
}

/* ---------------- SMP state ---------------- */

static struct {
    int active;
    int phase; // 0 idle, 1 wait confirm, 2 wait random, 3 done
    uint8_t preq[7];
    uint8_t pres[7];
    uint8_t prnd[16]; // internal
    uint8_t rrnd[16]; // internal
    uint8_t host_cnf[16]; // wire bytes
    int enc_key_size;
    uint8_t resp_key_dist;
    uint8_t pending_stk[16];
    int pending_stk_valid;
    uint8_t pending_key_dist;
    int key_distributed;
} g_smp;

static void smp_reset(void) {
    memset(&g_smp, 0, sizeof g_smp);
    g_smp.enc_key_size = 16;
}

static void log_hex(const char *tag, const uint8_t *d, int n);

static void smp_send(uint8_t code, const uint8_t *data, uint8_t len) {
    uint8_t pdu[23];
    if(len > 22) len = 22;
    pdu[0] = code;
    if(len) memcpy(pdu + 1, data, len);
    log_hex("smp tx", pdu, 1 + len);
    l2cap_send(0x0006, pdu, 1 + len);
}

static void smp_send_security_req(void) {
    uint8_t auth = SMP_AUTH_BONDING;
    smp_send(SMP_CMD_SECURITY_REQ, &auth, 1);
    logmsg("security request sent");
}

static void log_hex(const char *tag, const uint8_t *d, int n) {
    if(!g_debug) return;
    char line[128];
    int pos = snprintf(line, sizeof line, "%s", tag);
    for(int i = 0; i < n && pos < (int)sizeof line - 4; ++i)
        pos += snprintf(line + pos, sizeof line - (size_t)pos, " %02x", d[i]);
    logmsg("%s", line);
}

static void smp_fail(uint8_t reason) {
    smp_send(SMP_CMD_PAIRING_FAIL, &reason, 1);
    logmsg("pairing failed reason 0x%02x", reason);
    g_smp.active = 0;
    g_smp.phase = 0;
}

static void smp_handle(const uint8_t *p, int len) {
    if(len < 1) return;
    uint8_t code = p[0];
    uint8_t dlen = (uint8_t)(len - 1);
    const uint8_t *d = p + 1;
    log_hex("smp rx", p, len);

    switch(code) {
    case SMP_CMD_PAIRING_REQ: {
        if(dlen < 6) break;
        uint8_t req_io = d[0], req_oob = d[1], req_auth = d[2];
        uint8_t req_maxkey = d[3], req_initdist = d[4], req_respdist = d[5];
        (void)req_io; (void)req_oob; (void)req_initdist;
        logmsg("pairing request auth=0x%02x maxkey=%u respdist=0x%02x",
               req_auth, req_maxkey, req_respdist);
        if(req_maxkey < 7) { smp_fail(0x06); break; }
        g_smp.preq[0] = SMP_CMD_PAIRING_REQ;
        memcpy(g_smp.preq + 1, d, 6);

        uint8_t rsp[6];
        rsp[0] = 0x03; // NoInputNoOutput
        rsp[1] = 0x00; // OOB not present
        rsp[2] = SMP_AUTH_BONDING;
        rsp[3] = 0x10;
        rsp[4] = 0x00;
        rsp[5] = (uint8_t)(req_respdist & 0x01);
        g_smp.pres[0] = SMP_CMD_PAIRING_RSP;
        memcpy(g_smp.pres + 1, rsp, 6);
        g_smp.enc_key_size = req_maxkey < 16 ? req_maxkey : 16;
        g_smp.resp_key_dist = rsp[5];
        memset(g_smp.host_cnf, 0, sizeof g_smp.host_cnf);
        rand_bytes(g_smp.prnd, 16);
        g_smp.active = 1;
        g_smp.phase = 1;
        g_smp.pending_stk_valid = 0;
        g_smp.pending_key_dist = 0;
        g_smp.key_distributed = 0;
        smp_send(SMP_CMD_PAIRING_RSP, rsp, 6);
        logmsg("pairing response sent");
        break;
    }
    case SMP_CMD_PAIRING_CFM: {
        if(dlen < 16) break;
        if(!g_smp.active) {
            smp_fail(0x0c);
            break;
        }
        memcpy(g_smp.host_cnf, d, 16);
        if(g_smp.phase == 1) {
            uint8_t tk[16] = {0};
            uint8_t res[16], wire[16];
            smp_c1(tk, g_smp.prnd, g_smp.preq, g_smp.pres,
                   g_peer_addr_type, g_peer_addr_le, 0, g_our_addr_le, res);
            reverse_bytes(res, wire, 16);
            smp_send(SMP_CMD_PAIRING_CFM, wire, 16);
            g_smp.phase = 2;
            logmsg("pairing confirm sent");
        }
        break;
    }
    case SMP_CMD_PAIRING_RAND: {
        if(dlen < 16) break;
        if(!g_smp.active || g_smp.phase < 2) {
            smp_fail(0x0c);
            break;
        }
        reverse_bytes(d, g_smp.rrnd, 16);
        uint8_t tk[16] = {0};
        uint8_t res[16], expected[16];
        smp_c1(tk, g_smp.rrnd, g_smp.preq, g_smp.pres,
               g_peer_addr_type, g_peer_addr_le, 0, g_our_addr_le, res);
        reverse_bytes(res, expected, 16);
        if(memcmp(expected, g_smp.host_cnf, 16) != 0) {
            logmsg("pairing confirm mismatch");
            smp_fail(0x04);
            break;
        }
        uint8_t wire[16];
        reverse_bytes(g_smp.prnd, wire, 16);
        smp_send(SMP_CMD_PAIRING_RAND, wire, 16);

        smp_s1(tk, g_smp.prnd, g_smp.rrnd, g_smp.pending_stk);
        if(g_smp.enc_key_size < 16)
            memset(g_smp.pending_stk + g_smp.enc_key_size, 0,
                   (size_t)(16 - g_smp.enc_key_size));
        g_smp.pending_stk_valid = 1;
        g_smp.pending_key_dist = g_smp.resp_key_dist;
        g_smp.key_distributed = 0;
        g_smp.phase = 3;
        logmsg("pairing random exchanged, STK ready");
        break;
    }
    case SMP_CMD_PAIRING_FAIL:
        logmsg("remote pairing failed reason 0x%02x", dlen ? d[0] : 0);
        g_smp.active = 0;
        g_smp.phase = 0;
        g_smp.pending_stk_valid = 0;
        break;
    case SMP_CMD_ENCRYPT_INFO:
        logmsg("received remote encryption info");
        break;
    case SMP_CMD_MASTER_IDENT:
        logmsg("received remote master ident");
        break;
    case SMP_CMD_IDENT_INFO:
    case SMP_CMD_IDENT_ADDR:
    case SMP_CMD_SIGN_INFO:
        break;
    case SMP_CMD_SECURITY_REQ:
        break;
    default:
        logmsg("unknown SMP code 0x%02x", code);
        break;
    }
}

/* ---------------- input handling ---------------- */

static uint8_t g_usage_map[KEY_MAX + 1];
static uint8_t g_pressed[KEY_MAX + 1];
static uint8_t g_report[8];

#define GRAVE_LONG_PRESS_MS 1500u
#define GRAVE_TAP_MS 20u
static int g_grave_held = 0;
static int g_grave_fired = 0;
static uint64_t g_grave_down_ms = 0;
static uint64_t g_grave_tap_release_ms = 0;

static volatile sig_atomic_t g_stop = 0;
static int g_evfd = -1;

static void map_key(uint16_t code, uint8_t usage) {
    if(code <= KEY_MAX) g_usage_map[code] = usage;
}

static void build_usage_map(void) {
    map_key(KEY_ESC, 0x29);
    map_key(KEY_1, 0x1e); map_key(KEY_2, 0x1f); map_key(KEY_3, 0x20);
    map_key(KEY_4, 0x21); map_key(KEY_5, 0x22); map_key(KEY_6, 0x23);
    map_key(KEY_7, 0x24); map_key(KEY_8, 0x25); map_key(KEY_9, 0x26);
    map_key(KEY_0, 0x27);
    map_key(KEY_MINUS, 0x2d); map_key(KEY_EQUAL, 0x2e);
    map_key(KEY_BACKSPACE, 0x2a); map_key(KEY_TAB, 0x2b);
    map_key(KEY_Q, 0x14); map_key(KEY_W, 0x1a); map_key(KEY_E, 0x08);
    map_key(KEY_R, 0x15); map_key(KEY_T, 0x17); map_key(KEY_Y, 0x1c);
    map_key(KEY_U, 0x18); map_key(KEY_I, 0x0c); map_key(KEY_O, 0x12);
    map_key(KEY_P, 0x13);
    map_key(KEY_LEFTBRACE, 0x2f); map_key(KEY_RIGHTBRACE, 0x30);
    map_key(KEY_ENTER, 0x28);
    map_key(KEY_LEFTCTRL, 0xe0);
    map_key(KEY_A, 0x04); map_key(KEY_S, 0x16); map_key(KEY_D, 0x07);
    map_key(KEY_F, 0x09); map_key(KEY_G, 0x0a); map_key(KEY_H, 0x0b);
    map_key(KEY_J, 0x0d); map_key(KEY_K, 0x0e); map_key(KEY_L, 0x0f);
    map_key(KEY_SEMICOLON, 0x33); map_key(KEY_APOSTROPHE, 0x34);
    map_key(KEY_GRAVE, 0x35);
    map_key(KEY_LEFTSHIFT, 0xe1);
    map_key(KEY_BACKSLASH, 0x31);
    map_key(KEY_Z, 0x1d); map_key(KEY_X, 0x1b); map_key(KEY_C, 0x06);
    map_key(KEY_V, 0x19); map_key(KEY_B, 0x05); map_key(KEY_N, 0x11);
    map_key(KEY_M, 0x10);
    map_key(KEY_COMMA, 0x36); map_key(KEY_DOT, 0x37); map_key(KEY_SLASH, 0x38);
    map_key(KEY_RIGHTSHIFT, 0xe5);
    map_key(KEY_KPASTERISK, 0x55);
    map_key(KEY_LEFTALT, 0xe2);
    map_key(KEY_SPACE, 0x2c);
    map_key(KEY_CAPSLOCK, 0x39);
    map_key(KEY_F1, 0x3a); map_key(KEY_F2, 0x3b); map_key(KEY_F3, 0x3c);
    map_key(KEY_F4, 0x3d); map_key(KEY_F5, 0x3e); map_key(KEY_F6, 0x3f);
    map_key(KEY_F7, 0x40); map_key(KEY_F8, 0x41); map_key(KEY_F9, 0x42);
    map_key(KEY_F10, 0x43);
    map_key(KEY_NUMLOCK, 0x53);
    map_key(KEY_SCROLLLOCK, 0x47);
    map_key(KEY_KP7, 0x5f); map_key(KEY_KP8, 0x60); map_key(KEY_KP9, 0x61);
    map_key(KEY_KPMINUS, 0x56);
    map_key(KEY_KP4, 0x5c); map_key(KEY_KP5, 0x5d); map_key(KEY_KP6, 0x5e);
    map_key(KEY_KPPLUS, 0x57);
    map_key(KEY_KP1, 0x59); map_key(KEY_KP2, 0x5a); map_key(KEY_KP3, 0x5b);
    map_key(KEY_KP0, 0x62); map_key(KEY_KPDOT, 0x63);
    map_key(KEY_102ND, 0x64);
    map_key(KEY_F11, 0x44); map_key(KEY_F12, 0x45);
    map_key(KEY_RO, 0x87);
    map_key(KEY_KATAKANAHIRAGANA, 0x88);
    map_key(KEY_YEN, 0x89);
    map_key(KEY_HENKAN, 0x8a);
    map_key(KEY_MUHENKAN, 0x8b);
    map_key(KEY_KPENTER, 0x58);
    map_key(KEY_RIGHTCTRL, 0xe4);
    map_key(KEY_KPSLASH, 0x54);
    map_key(KEY_SYSRQ, 0x46);
    map_key(KEY_RIGHTALT, 0xe6);
    map_key(KEY_HOME, 0x4a);
    map_key(KEY_UP, 0x52);
    map_key(KEY_PAGEUP, 0x4b);
    map_key(KEY_LEFT, 0x50);
    map_key(KEY_RIGHT, 0x4f);
    map_key(KEY_END, 0x4d);
    map_key(KEY_DOWN, 0x51);
    map_key(KEY_PAGEDOWN, 0x4e);
    map_key(KEY_INSERT, 0x49);
    map_key(KEY_DELETE, 0x4c);
    map_key(KEY_PAUSE, 0x48);
    map_key(KEY_LEFTMETA, 0xe3);
    map_key(KEY_RIGHTMETA, 0xe7);
    map_key(KEY_COMPOSE, 0x65);
}

static void notify_input_report(void) {
    if(!g_connected) return;
    memcpy(val_input_report, g_report, 8);
    memcpy(val_boot_input, g_report, 8);
    if(val_cccd_boot[0] & 0x01) notify_report_now(27, g_report, 8);
    if(val_cccd_report[0] & 0x01) notify_report_now(32, val_input_report, 8);
}

static void rebuild_report(void) {
    uint8_t rep[8] = {0};
    uint8_t mod = 0;
    int n = 0;
    for(int code = 0; code <= KEY_MAX; ++code) {
        if(!g_pressed[code]) continue;
        uint8_t u = g_usage_map[code];
        if(!u) continue;
        if(u >= 0xe0 && u <= 0xe7) {
            mod |= (uint8_t)(1u << (u - 0xe0));
        } else if(n < 6) {
            rep[2 + n++] = u;
        }
    }
    rep[0] = mod;
    if(memcmp(rep, g_report, 8) != 0) {
        memcpy(g_report, rep, 8);
        if(g_debug)
            logmsg("report %02x %02x %02x %02x %02x %02x %02x %02x",
                   rep[0], rep[1], rep[2], rep[3], rep[4], rep[5], rep[6], rep[7]);
        notify_input_report();
    }
}

static void trigger_exit(void) {
    logmsg("grave long press: leaving BLE keyboard mode");
    pid_t pid = fork();
    if(pid == 0) {
        if(g_evfd >= 0) close(g_evfd);
        if(g_tty >= 0) close(g_tty);
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
        execl(BLE_EXIT_SCRIPT, "bt-off", (char *)NULL);
        _exit(127);
    }
    g_stop = 1;
}

static void handle_key_event(uint16_t code, int value) {
    if(code > KEY_MAX) return;
    if(code == KEY_GRAVE) {
        uint64_t evnow = now_ms();
        if(value == 1) {
            if(g_pressed[KEY_GRAVE]) {
                g_pressed[KEY_GRAVE] = 0;
                g_grave_tap_release_ms = 0;
                rebuild_report();
            }
            g_grave_held = 1;
            g_grave_fired = 0;
            g_grave_down_ms = evnow;
        } else if(value == 2) {
            if(g_grave_held && !g_grave_fired &&
               evnow - g_grave_down_ms >= GRAVE_LONG_PRESS_MS) {
                g_grave_fired = 1;
                trigger_exit();
            }
        } else {
            if(g_grave_held && !g_grave_fired) {
                if(evnow - g_grave_down_ms >= GRAVE_LONG_PRESS_MS) {
                    g_grave_fired = 1;
                    trigger_exit();
                } else if(g_connected) {
                    g_pressed[KEY_GRAVE] = 1;
                    g_grave_tap_release_ms = evnow + GRAVE_TAP_MS;
                    rebuild_report();
                }
            }
            g_grave_held = 0;
        }
        return;
    }
    if(value == 2) return;
    int pressed = value != 0;
    if(g_pressed[code] != (uint8_t)pressed) {
        g_pressed[code] = (uint8_t)pressed;
        rebuild_report();
    }
}

static void process_input(void) {
    if(g_evfd < 0) return;
    struct input_event evs[32];
    for(;;) {
        ssize_t n = read(g_evfd, evs, sizeof evs);
        if(n <= 0) break;
        size_t cnt = (size_t)n / sizeof evs[0];
        for(size_t i = 0; i < cnt; ++i) {
            if(evs[i].type != EV_KEY) continue;
            handle_key_event(evs[i].code, evs[i].value);
            if(g_stop) return;
        }
    }
}

static void timer_tick(void) {
    if(g_grave_tap_release_ms && now_ms() >= g_grave_tap_release_ms) {
        g_grave_tap_release_ms = 0;
        if(g_pressed[KEY_GRAVE]) {
            g_pressed[KEY_GRAVE] = 0;
            rebuild_report();
        }
    }
}

static void clear_input_state(void) {
    memset(g_pressed, 0, sizeof g_pressed);
    memset(g_report, 0, 8);
    memset(val_input_report, 0, sizeof val_input_report);
    memcpy(val_boot_input, g_report, 8);
    g_grave_held = 0;
    g_grave_fired = 0;
    g_grave_tap_release_ms = 0;
}

/* ---------------- HCI event handling ---------------- */

static void adv_enable_async(void) {
    uint8_t en = 1;
    cmd_enqueue(0x200a, &en, 1);
}

static void reset_att_state(void) {
    val_cccd_svc_changed[0] = val_cccd_svc_changed[1] = 0;
    val_cccd_boot[0] = val_cccd_boot[1] = 0;
    val_cccd_report[0] = val_cccd_report[1] = 0;
    val_proto_mode[0] = 1;
    val_hid_cp[0] = 0;
    val_boot_output[0] = 0;
    val_output_report[0] = 0;
    clear_input_state();
}

static void handle_le_conn_complete(const uint8_t *d, int dlen) {
    if(dlen < 18) return;
    uint8_t status = d[0];
    uint16_t handle = (uint16_t)(d[1] | (d[2] << 8));
    uint8_t role = d[3];
    uint8_t addr_type = d[4];
    if(status != 0) {
        logmsg("le connection failed status 0x%02x", status);
        adv_enable_async();
        return;
    }
    g_conn_handle = handle;
    g_connected = 1;
    g_peer_addr_type = addr_type;
    memcpy(g_peer_addr_le, d + 5, 6);
    char disp[18];
    uint8_t tmp[6];
    reverse_bytes(g_peer_addr_le, tmp, 6);
    mac_to_str(tmp, disp);
    logmsg("connected handle=0x%04x role=%u peer=%s type=%u", handle, role, disp, addr_type);

    g_l2_len = 0;
    aclq_clear();
    reset_att_state();
    smp_reset();
    g_smp.enc_key_size = 16;
    g_l2_len = 0;

    smp_send_security_req();
}

static void handle_disconnect(const uint8_t *p, int plen) {
    if(plen < 3) return;
    uint16_t handle = (uint16_t)(p[1] | (p[2] << 8));
    uint8_t reason = plen >= 4 ? p[3] : 0;
    logmsg("disconnected handle=0x%04x reason=0x%02x", handle, reason);
    if(g_connected && handle == g_conn_handle) {
        g_connected = 0;
        g_conn_handle = 0;
        aclq_clear();
        g_l2_len = 0;
        reset_att_state();
        g_smp.active = 0;
        g_smp.phase = 0;
        g_smp.pending_stk_valid = 0;
        adv_enable_async();
    }
}

static void handle_encrypt_change(const uint8_t *p, int plen) {
    if(plen < 3) return;
    uint8_t status = p[0];
    uint16_t handle = (uint16_t)(p[1] | (p[2] << 8));
    uint8_t encrypt = plen >= 4 ? p[3] : 0;
    if(!g_connected || handle != g_conn_handle) return;
    logmsg("encryption change status=0x%02x encrypt=%u", status, encrypt);
    if(status != 0) {
        bond_clear();
        return;
    }
    if(!encrypt) return;
    if(g_smp.pending_stk_valid) g_smp.pending_stk_valid = 0;
    if((g_smp.pending_key_dist & 0x01) && !g_smp.key_distributed) {
        uint8_t ltk[16], ediv[2], rand8[8];
        rand_bytes(ltk, 16);
        rand_bytes(ediv, 2);
        rand_bytes(rand8, 8);
        smp_send(SMP_CMD_ENCRYPT_INFO, ltk, 16);
        uint8_t mi[10];
        memcpy(mi, ediv, 2);
        memcpy(mi + 2, rand8, 8);
        smp_send(SMP_CMD_MASTER_IDENT, mi, 10);
        bond_save(g_peer_addr_le, ltk, ediv, rand8);
        g_smp.key_distributed = 1;
        g_smp.pending_key_dist &= ~0x01;
        g_smp.active = 0;
        g_smp.phase = 0;
        logmsg("sent LTK/EDIV/Rand");
    }
    if(g_bond.valid) cccd_load();
    if(val_cccd_boot[0] & 0x01) notify_report_now(27, val_boot_input, 8);
    if(val_cccd_report[0] & 0x01) notify_report_now(32, val_input_report, 8);
}

static void handle_ltk_request(const uint8_t *d, int dlen) {
    if(dlen < 12) return;
    uint16_t handle = (uint16_t)(d[0] | (d[1] << 8));
    const uint8_t *rand8 = d + 2;
    uint8_t ediv[2] = {d[10], d[11]};
    uint8_t ltk[16];
    int have = 0;
    int is_stk = 0;
    if(g_smp.pending_stk_valid && ediv[0] == 0 && ediv[1] == 0 &&
       rand8[0] == 0 && rand8[1] == 0 && rand8[2] == 0 && rand8[3] == 0 &&
       rand8[4] == 0 && rand8[5] == 0 && rand8[6] == 0 && rand8[7] == 0) {
        memcpy(ltk, g_smp.pending_stk, 16);
        have = 1;
        is_stk = 1;
    } else if(g_bond.valid &&
              memcmp(ediv, g_bond.ediv, 2) == 0 &&
              memcmp(rand8, g_bond.rand, 8) == 0) {
        memcpy(ltk, g_bond.ltk, 16);
        have = 1;
    } else if(g_bond.valid) {
        logmsg("ltk request: bond ediv/rand mismatch");
    }
    if(!have) {
        logmsg("ltk request: no key, negative reply");
        uint8_t cp[2] = {(uint8_t)(handle & 0xff), (uint8_t)(handle >> 8)};
        cmd_enqueue(0x201b, cp, 2);
        return;
    }
    uint8_t cp[18];
    cp[0] = (uint8_t)(handle & 0xff);
    cp[1] = (uint8_t)(handle >> 8);
    memcpy(cp + 2, ltk, 16);
    cmd_enqueue(0x201a, cp, 18);
    logmsg("ltk request: replied (%s)", is_stk ? "STK" : "bond LTK");
}

static void handle_le_meta(const uint8_t *params, int plen) {
    if(plen < 1) return;
    uint8_t sub = params[0];
    const uint8_t *d = params + 1;
    int dlen = plen - 1;
    if(sub == 0x01) {
        handle_le_conn_complete(d, dlen);
    } else if(sub == 0x03) {
        if(dlen >= 9) {
            uint16_t handle = (uint16_t)(d[1] | (d[2] << 8));
            uint16_t interval = (uint16_t)(d[3] | (d[4] << 8));
            uint16_t latency = (uint16_t)(d[5] | (d[6] << 8));
            uint16_t timeout = (uint16_t)(d[7] | (d[8] << 8));
            logmsg("conn update status=0x%02x handle=0x%04x interval=%u latency=%u timeout=%u",
                   d[0], handle, interval, latency, timeout);
        }
    } else if(sub == 0x05) {
        handle_ltk_request(d, dlen);
    } else {
        DBG("le meta subevent 0x%02x len %d", sub, dlen);
    }
}

static void handle_event(const uint8_t *p) {
    uint8_t evt = p[0];
    uint8_t plen = p[1];
    const uint8_t *params = p + 2;
    // p was copied without H4 type; length already validated by parser
    switch(evt) {
    case 0x0e: // Command Complete
        if(plen >= 3) {
            uint8_t ncmd = params[0];
            uint16_t op = (uint16_t)(params[1] | (params[2] << 8));
            g_cmd_credits = ncmd;
            if(plen >= 4) {
                uint8_t status = params[3];
                if(status != 0)
                    logmsg("cmd 0x%04x complete status 0x%02x", op, status);
                else if(op == 0x200a)
                    logmsg("advertising enabled");
            }
            pump_cmds();
        }
        break;
    case 0x0f: // Command Status
        if(plen >= 4) {
            uint8_t status = params[0];
            uint8_t ncmd = params[1];
            uint16_t op = (uint16_t)(params[2] | (params[3] << 8));
            g_cmd_credits = ncmd;
            if(status != 0)
                logmsg("cmd 0x%04x status 0x%02x", op, status);
            pump_cmds();
        }
        break;
    case 0x13: // Number Of Completed Packets
        if(plen >= 1) {
            int n = params[0];
            for(int i = 0; i < n && 1 + (i + 1) * 4 <= plen + 1; ++i) {
                uint16_t cnt = (uint16_t)(params[1 + i * 4 + 2] | (params[1 + i * 4 + 3] << 8));
                g_acl_credits += cnt;
            }
            DBG("num completed pkts n=%d credits=%d queued=%d", n, g_acl_credits, g_aclq_count);
            pump_acl();
        }
        break;
    case 0x05:
        handle_disconnect(params, plen);
        break;
    case 0x08:
        handle_encrypt_change(params, plen);
        break;
    case 0x3e:
        handle_le_meta(params, plen);
        break;
    default:
        DBG("hci event 0x%02x len %d", evt, plen);
        break;
    }
}

/* ---------------- incoming ACL reassembly ---------------- */

static void handle_l2cap(uint16_t cid, const uint8_t *data, int len) {
    if(cid == 0x0004) att_handle(data, len);
    else if(cid == 0x0006) smp_handle(data, len);
    else DBG("l2cap cid 0x%04x len %d", cid, len);
}

static void handle_acl(const uint8_t *pkt, int len) {
    if(len < 4 || !g_connected) return;
    uint16_t hf = (uint16_t)(pkt[0] | (pkt[1] << 8));
    uint16_t handle = hf & 0x0fff;
    uint8_t pb = (uint8_t)((hf >> 12) & 0x03);
    uint16_t dlen = (uint16_t)(pkt[2] | (pkt[3] << 8));
    if(handle != g_conn_handle) {
        DBG("acl for unknown handle 0x%04x", handle);
        return;
    }
    if(dlen > len - 4) dlen = (uint16_t)(len - 4);
    if(pb == 0x00 || pb == 0x02 || pb == 0x03) {
        g_l2_len = 0;
    } else if(pb == 0x01) {
        if(g_l2_len == 0) return;
    } else {
        return;
    }
    if(g_l2_len + dlen > (int)sizeof g_l2_rx) {
        g_l2_len = 0;
        return;
    }
    memcpy(g_l2_rx + g_l2_len, pkt + 4, dlen);
    g_l2_len += dlen;

    while(g_l2_len >= 4) {
        uint16_t l2len = (uint16_t)(g_l2_rx[0] | (g_l2_rx[1] << 8));
        uint16_t cid = (uint16_t)(g_l2_rx[2] | (g_l2_rx[3] << 8));
        if(l2len > sizeof g_l2_rx - 4) {
            g_l2_len = 0;
            break;
        }
        if(g_l2_len < 4 + (int)l2len) break;
        handle_l2cap(cid, g_l2_rx + 4, l2len);
        int consumed = 4 + (int)l2len;
        memmove(g_l2_rx, g_l2_rx + consumed, (size_t)(g_l2_len - consumed));
        g_l2_len -= consumed;
    }
}

static void handle_packet(int type, const uint8_t *buf) {
    if(type == 0x04) {
        handle_event(buf);
    } else if(type == 0x02) {
        int dlen = buf[2] | (buf[3] << 8);
        handle_acl(buf, 4 + dlen);
    }
}

static void drain_uart(void) {
    for(;;) {
        int r = h4_read_nonblock();
        if(r < 0) {
            logmsg("tty read error: %s", strerror(errno));
            g_stop = 1;
            return;
        }
        if(r == 0) {
            uint8_t out[2048];
            int type;
            while(h4_take_packet(out, sizeof out, &type, 0) == 1)
                handle_packet(type, out);
            return;
        }
    }
}

/* ---------------- firmware bringup ---------------- */

static int load_firmware(const char *path) {
    FILE *f = fopen(path, "rb");
    if(!f) return -1;
    uint8_t hdr[3];
    uint8_t params[256];
    uint8_t ret[64];
    int count = 0;
    while(fread(hdr, 1, 3, f) == 3) {
        uint16_t op = (uint16_t)(hdr[0] | (hdr[1] << 8));
        uint8_t plen = hdr[2];
        if(plen && fread(params, 1, plen, f) != plen) break;
        int r = cmd_sync(op, params, plen, ret, sizeof ret, 1500);
        if(r < 0) {
            logmsg("fw record %d op 0x%04x timeout r=%d", count, op, r);
            fclose(f);
            return -1;
        }
        if(r > 0 && ret[0] != 0) {
            logmsg("fw record %d op 0x%04x status 0x%02x", count, op, ret[0]);
            fclose(f);
            return -1;
        }
        count++;
    }
    fclose(f);
    logmsg("loaded %d firmware records from %s", count, path);
    return count > 0 ? 0 : -1;
}

static int env_int(const char *name, int def, int lo, int hi) {
    const char *v = getenv(name);
    if(!v || !*v) return def;
    long n = strtol(v, NULL, 0);
    if(n < lo) n = lo;
    if(n > hi) n = hi;
    return (int)n;
}

static int adv_configure_sync(void) {
    uint8_t ret[64];
    uint8_t dis = 0;
    int r = cmd_sync(0x200a, &dis, 1, ret, sizeof ret, 500);
    if(r < 0) { logmsg("adv disable timeout"); return -1; }

    int imin_ms = env_int("BLE_ADV_INTERVAL_MS", 20, 20, 10240);
    int imax_ms = env_int("BLE_ADV_MAX_MS", imin_ms * 2, 20, 10240);
    if(imax_ms < imin_ms) imax_ms = imin_ms;
    uint16_t imin = (uint16_t)(imin_ms * 1000 / 625);
    uint16_t imax = (uint16_t)(imax_ms * 1000 / 625);
    int channels = env_int("BLE_ADV_CHANNELS", 0x07, 1, 0x07);
    logmsg("adv interval %d-%d ms channels=0x%02x", imin_ms, imax_ms, channels);

    uint8_t p[15];
    memset(p, 0, sizeof p);
    p[0] = (uint8_t)(imin & 0xff); p[1] = (uint8_t)(imin >> 8);
    p[2] = (uint8_t)(imax & 0xff); p[3] = (uint8_t)(imax >> 8);
    p[4] = 0x00; // ADV_IND
    p[5] = 0x00; // public address
    p[6] = 0x00; // direct addr type
    memset(p + 7, 0, 6);
    p[13] = (uint8_t)channels;
    p[14] = 0x00;
    r = cmd_sync(0x2006, p, 15, ret, sizeof ret, 1000);
    if(r < 1 || ret[0] != 0) {
        logmsg("set adv params failed r=%d status=%d", r, r >= 1 ? ret[0] : -1);
        return -1;
    }

    uint8_t ad[32];
    memset(ad, 0, sizeof ad);
    int n = 0;
    uint8_t payload[31];
    int m = 0;
    payload[m++] = 2; payload[m++] = 0x01; payload[m++] = 0x06; // flags
    payload[m++] = 3; payload[m++] = 0x03; payload[m++] = 0x12; payload[m++] = 0x18; // HID 0x1812
    payload[m++] = 3; payload[m++] = 0x19; payload[m++] = 0xc1; payload[m++] = 0x03; // appearance keyboard
    static const char name[] = "Pomera DM250";
    payload[m++] = 13; payload[m++] = 0x09;
    memcpy(payload + m, name, 12);
    m += 12;
    n = m;
    ad[0] = (uint8_t)n;
    memcpy(ad + 1, payload, (size_t)n);
    r = cmd_sync(0x2008, ad, 32, ret, sizeof ret, 1000);
    if(r < 1 || ret[0] != 0) {
        logmsg("set adv data failed r=%d status=%d", r, r >= 1 ? ret[0] : -1);
        return -1;
    }

    // scan response data: repeat name in case central filters adv payload
    uint8_t sr[32];
    memset(sr, 0, sizeof sr);
    static const char sname[] = "Pomera DM250";
    sr[0] = 14;
    sr[1] = 13;
    sr[2] = 0x09;
    memcpy(sr + 3, sname, 12);
    r = cmd_sync(0x2009, sr, 32, ret, sizeof ret, 1000);
    if(r >= 1 && ret[0] != 0)
        logmsg("set scan rsp failed status=0x%02x", ret[0]);

    if(env_int("BLE_ADV_DISABLE", 0, 0, 1)) {
        logmsg("advertising left disabled by env");
        return 0;
    }
    uint8_t en = 1;
    r = cmd_sync(0x200a, &en, 1, ret, sizeof ret, 1000);
    if(r < 1 || ret[0] != 0) {
        logmsg("adv enable failed r=%d status=%d", r, r >= 1 ? ret[0] : -1);
        return -1;
    }
    return 0;
}

static int bringup(void) {
    int reset_ok = 0;
    for(int attempt = 1; attempt <= 10; ++attempt) {
        if(g_tty >= 0) {
            close(g_tty);
            g_tty = -1;
        }
        g_h4len = 0;
        g_tty = tty_open();
        if(g_tty < 0) {
            msleep(200);
            continue;
        }
        uint8_t ret[64];
        int r = cmd_sync(0x0c03, NULL, 0, ret, sizeof ret, 600);
        if(r >= 1 && ret[0] == 0) {
            logmsg("hci reset ok on attempt %d", attempt);
            reset_ok = 1;
            break;
        }
        DBG("hci reset attempt %d failed r=%d status=%d", attempt, r, r >= 1 ? ret[0] : -1);
        msleep(150);
    }
    if(!reset_ok) {
        logmsg("hci reset failed after retries");
        return -1;
    }

    uint8_t ret[64];
    int r = cmd_sync(0xfc2e, NULL, 0, ret, sizeof ret, 1000);
    if(r < 1 || ret[0] != 0) {
        logmsg("broadcom minidriver failed r=%d status=%d", r, r >= 1 ? ret[0] : -1);
        return -1;
    }

    const char *fw = BLE_FW_PATH;
    if(access(fw, R_OK) != 0) fw = BLE_FW_PATH_ALT;
    if(access(fw, R_OK) != 0) {
        logmsg("firmware file not found");
        return -1;
    }
    if(load_firmware(fw) < 0) return -1;
    msleep(200);

    // After Launch RAM the controller boots the patched firmware and drops
    // early commands until it is ready, so retry until HCI Reset answers.
    int post_ok = 0;
    for(int i = 0; i < 10; ++i) {
        r = cmd_sync(0x0c03, NULL, 0, ret, sizeof ret, 1000);
        if(r >= 1 && ret[0] == 0) { post_ok = 1; break; }
        msleep(100);
    }
    if(!post_ok) {
        logmsg("post-fw reset failed after retries");
        return -1;
    }

    derive_our_addr();
    r = cmd_sync(0xfc01, g_our_addr_le, 6, ret, sizeof ret, 1000);
    if(r < 1 || ret[0] != 0)
        logmsg("write bd_addr status r=%d status=%d", r, r >= 1 ? ret[0] : -1);

    r = cmd_sync(0x1009, NULL, 0, ret, sizeof ret, 1000);
    if(r >= 7 && ret[0] == 0) {
        if(memcmp(ret + 1, g_our_addr_le, 6) != 0) {
            logmsg("read bd_addr mismatch (got %02x:%02x:%02x:%02x:%02x:%02x), using read value",
                   ret[6], ret[5], ret[4], ret[3], ret[2], ret[1]);
            memcpy(g_our_addr_le, ret + 1, 6);
        }
    } else {
        logmsg("read bd_addr failed r=%d", r);
    }

    uint8_t mask[8] = {0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x20};
    r = cmd_sync(0x0c01, mask, 8, ret, sizeof ret, 1000);
    if(r < 1 || ret[0] != 0) logmsg("set event mask failed r=%d status=%d", r, r >= 1 ? ret[0] : -1);

    uint8_t lehs[2] = {0x01, 0x00};
    r = cmd_sync(0x0c6d, lehs, 2, ret, sizeof ret, 1000);
    if(r < 1 || ret[0] != 0) logmsg("write le host support failed r=%d status=%d", r, r >= 1 ? ret[0] : -1);

    uint8_t lemask[8] = {0x1f, 0, 0, 0, 0, 0, 0, 0};
    r = cmd_sync(0x2001, lemask, 8, ret, sizeof ret, 1000);
    if(r < 1 || ret[0] != 0) logmsg("le set event mask failed r=%d status=%d", r, r >= 1 ? ret[0] : -1);

    r = cmd_sync(0x2002, NULL, 0, ret, sizeof ret, 1000);
    if(r >= 4 && ret[0] == 0) {
        g_le_mtu = (int)(ret[1] | (ret[2] << 8));
        g_le_pkts = ret[3];
        logmsg("le buffer size mtu=%d pkts=%d", g_le_mtu, g_le_pkts);
    } else {
        logmsg("le read buffer size failed r=%d status=%d", r, r >= 1 ? ret[0] : -1);
        g_le_mtu = 27;
        g_le_pkts = 4;
    }
    if(g_le_mtu < 27 || g_le_mtu > 251) g_le_mtu = 27;
    if(g_le_pkts <= 0) g_le_pkts = 4;
    g_acl_credits = g_le_pkts;

    if(adv_configure_sync() < 0) return -1;
    return 0;
}

/* ---------------- main ---------------- */

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

#ifndef BLE_UNIT_TEST
int main(void) {
    setvbuf(stderr, NULL, _IONBF, 0);
    if(getenv("BLE_KBD_DEBUG") && getenv("BLE_KBD_DEBUG")[0] != '0') g_debug = 1;
    if(getenv("BLE_TTY_DEV") && getenv("BLE_TTY_DEV")[0]) g_tty_dev = getenv("BLE_TTY_DEV");
    if(getenv("BLE_INPUT_DEV") && getenv("BLE_INPUT_DEV")[0]) g_input_dev = getenv("BLE_INPUT_DEV");

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    build_usage_map();
    bond_load();

    logmsg("starting, tty=%s input=%s", g_tty_dev, g_input_dev);
    if(bringup() < 0) {
        logmsg("bringup failed");
        if(g_tty >= 0) close(g_tty);
        return 1;
    }

    g_evfd = open(g_input_dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if(g_evfd < 0) {
        logmsg("open %s failed: %s", g_input_dev, strerror(errno));
    } else if(ioctl(g_evfd, EVIOCGRAB, 1) < 0) {
        logmsg("EVIOCGRAB failed: %s", strerror(errno));
    }

    logmsg("ready, advertising as Pomera DM250");

    while(!g_stop) {
        timer_tick();
        int timeout = 50;
        if(g_grave_tap_release_ms) {
            uint64_t t = now_ms();
            if(g_grave_tap_release_ms > t) {
                uint64_t rem = g_grave_tap_release_ms - t;
                if(rem < (uint64_t)timeout) timeout = (int)rem;
                if(timeout < 1) timeout = 1;
            } else {
                timeout = 1;
            }
        }
        struct pollfd pfds[2];
        int nfds = 0;
        pfds[nfds].fd = g_tty;
        pfds[nfds].events = POLLIN;
        nfds++;
        if(g_evfd >= 0) {
            pfds[nfds].fd = g_evfd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        int pr = poll(pfds, (nfds_t)nfds, timeout);
        if(pr < 0) {
            if(errno == EINTR) continue;
            logmsg("poll failed: %s", strerror(errno));
            break;
        }
        if(pr > 0) {
            if(pfds[0].revents & (POLLIN | POLLHUP | POLLERR))
                drain_uart();
            if(g_evfd >= 0 && nfds > 1 && (pfds[1].revents & POLLIN))
                process_input();
        }
        timer_tick();
    }

    if(g_evfd >= 0) {
        ioctl(g_evfd, EVIOCGRAB, 0);
        close(g_evfd);
    }
    if(g_tty >= 0) close(g_tty);
    logmsg("exiting");
    return 0;
}
#endif
