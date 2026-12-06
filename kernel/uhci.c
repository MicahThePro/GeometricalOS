#include "uhci.h"
#include "pci.h"
#include "io.h"
#include "input.h"
#include "gfx.h"
#include "serial.h"
#include "xhci.h"

/* UTM's default pointer is a USB tablet on the classic UHCI bus (-usb),
 * not on xHCI. The PS/2 mouse is a separate path. */

#define MAX_HC  2
#define MAX_HID 8

#define PID_SETUP 0x2Du
#define PID_IN    0x69u
#define PID_OUT   0xE1u

#define TD_ACTIVE (1u << 23)
#define TD_STALL  (1u << 22)
#define TD_BABBLE (1u << 20)
#define TD_CRC    (1u << 18)
#define TD_BSTUFF (1u << 17)
#define TD_LS     (1u << 26)
#define TD_CERR   (3u << 27)
#define TD_SPD    (1u << 29)
#define TD_ERR    (TD_STALL | TD_BABBLE | TD_CRC | TD_BSTUFF)

typedef struct {
    uint32_t link;
    uint32_t sts;
    uint32_t token;
    uint32_t buf;
} Td;

typedef struct {
    uint32_t link;
    uint32_t el;
    uint32_t pad0, pad1;
} Qh;

typedef struct Hc {
    uint16_t io;
    int next_addr;
    uint32_t *frame;
    Qh *cqh;
    Td *td;
    uint8_t *buf;
} Hc;

typedef struct {
    Hc *hc;
    Qh *qh;
    Td *td;
    uint8_t report[8];
    uint8_t prev[8];
    uint8_t addr, ep, kind, low, toggle, mps;
} Hid;

static Hc hcs[MAX_HC];
static int hc_n;
static Hid hids[MAX_HID];
static int hid_n;
static uint8_t cfgbuf[256];
static uint8_t rdesc[128];

static uint32_t phys(const void *p) { return (uint32_t)(uintptr_t)p; }

/* qemu32, which UTM uses for a lot of i386 machines, has no CLFLUSH.
 * The instruction is a #UD there, and that resets the VM before Setup. */
static int clflush_ok(void) {
    static int checked, ok;
    if (!checked) {
        uint32_t a, b, c, d;
        __asm__ volatile ("cpuid"
                          : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                          : "a"(1));
        ok = (d & (1u << 19)) != 0;
        checked = 1;
    }
    return ok;
}

static void flush(void *p, uint32_t n) {
    if (!p || !n || !clflush_ok()) return;
    uintptr_t a = (uintptr_t)p & ~63u;
    uintptr_t end = ((uintptr_t)p + n + 63u) & ~63u;
    for (; a < end; a += 64)
        __asm__ volatile ("clflush (%0)" :: "r"(a) : "memory");
    __asm__ volatile ("mfence" ::: "memory");
}

static void *alloc_align(uint32_t size, uint32_t align) {
    uint8_t *raw = xhci_heap_alloc(size + align);
    if (!raw) return 0;
    uintptr_t a = ((uintptr_t)raw + align - 1u) & ~(uintptr_t)(align - 1u);
    memset((void *)a, 0, size);
    return (void *)a;
}

static uint16_t ur(Hc *hc, int reg) { return inw((uint16_t)(hc->io + reg)); }
static void uw(Hc *hc, int reg, uint16_t v) { outw((uint16_t)(hc->io + reg), v); }

static void td_set(Td *td, int low, int inn, uint32_t pid, int addr, int ep,
                   int toggle, void *data, int len) {
    td->link = 1;
    td->sts = TD_ACTIVE | TD_CERR | (low ? TD_LS : 0) | (inn ? TD_SPD : 0);
    uint32_t ml = len ? (uint32_t)(len - 1) : 0x7FFu;
    td->token = pid | ((uint32_t)addr << 8) | ((uint32_t)(ep & 15) << 15) |
                ((uint32_t)(toggle & 1) << 19) | (ml << 21);
    td->buf = data ? phys(data) : 0;
}

static int actual(const Td *td) {
    uint32_t n = td->sts & 0x7FFu;
    if (n == 0x7FFu) return 0;
    return (int)n + 1;
}

static int run_td(Hc *hc, Td *td) {
    flush(td, sizeof(*td));
    if (td->buf) flush((void *)(uintptr_t)td->buf, 64);
    hc->cqh->el = phys(td);
    flush(hc->cqh, sizeof(*hc->cqh));
    int rc = -1;
    for (int i = 0; i < 250; i++) {
        flush(td, sizeof(*td));
        if ((td->sts & TD_ACTIVE) == 0) {
            rc = (td->sts & TD_ERR) ? -1 : 0;
            break;
        }
        timer_wait_ms(1);
    }
    hc->cqh->el = 1;
    flush(hc->cqh, sizeof(*hc->cqh));
    return rc;
}

static int ctrl(Hc *hc, int addr, int low, int mps, uint8_t rt, uint8_t req,
                uint16_t value, uint16_t index, void *data, int len) {
    if (mps < 8) mps = 8;
    if (mps > 64) mps = 64;
    if (len < 0) len = 0;
    if (len > 240) len = 240;
    int in = (rt & 0x80) != 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint8_t *setup = hc->buf;
        uint8_t *payload = hc->buf + 16;
        setup[0] = rt;
        setup[1] = req;
        setup[2] = (uint8_t)value;
        setup[3] = (uint8_t)(value >> 8);
        setup[4] = (uint8_t)index;
        setup[5] = (uint8_t)(index >> 8);
        setup[6] = (uint8_t)len;
        setup[7] = (uint8_t)(len >> 8);
        if (!in && len && data) memcpy(payload, data, (size_t)len);
        flush(hc->buf, 16u + (uint32_t)len);
        td_set(&hc->td[0], low, 0, PID_SETUP, addr, 0, 0, setup, 8);
        if (run_td(hc, &hc->td[0])) {
            timer_wait_ms(5);
            continue;
        }
        int toggle = 1;
        int off = 0;
        int failed = 0;
        while (off < len) {
            int chunk = len - off;
            if (chunk > mps) chunk = mps;
            td_set(&hc->td[1], low, in, in ? PID_IN : PID_OUT, addr, 0, toggle,
                   payload + off, chunk);
            if (run_td(hc, &hc->td[1])) { failed = 1; break; }
            int got = in ? actual(&hc->td[1]) : chunk;
            if (got < 0) got = 0;
            if (in && got > chunk) got = chunk;
            toggle ^= 1;
            off += got;
            if (in && got < chunk) break;
        }
        if (failed) {
            timer_wait_ms(5);
            continue;
        }
        /* No-data and host-to-device transfers status with an IN packet. */
        int status_in = !in;
        td_set(&hc->td[2], low, status_in, status_in ? PID_IN : PID_OUT, addr, 0, 1, 0, 0);
        if (run_td(hc, &hc->td[2])) {
            timer_wait_ms(5);
            continue;
        }
        if (in && len && data) {
            flush(payload, (uint32_t)len);
            int n = off < len ? off : len;
            memcpy(data, payload, (size_t)n);
        }
        return 0;
    }
    return -1;
}

static int looks_tablet(const uint8_t *r, int n) {
    if (n < 4 || r[0] != 0x05 || r[1] != 0x01 || r[2] != 0x09 || r[3] != 0x02) return 0;
    for (int i = 0; i + 2 < n; i++)
        if (r[i] == 0x26 && r[i + 1] == 0xFF && r[i + 2] == 0x7F) return 1;
    return 0;
}

static void arm(Hid *h) {
    memset(h->report, 0, sizeof(h->report));
    int n = h->mps;
    if (n < 1) n = 1;
    if (n > (int)sizeof(h->report)) n = (int)sizeof(h->report);
    td_set(h->td, h->low, 1, PID_IN, h->addr, h->ep, h->toggle, h->report, n);
    flush(h->report, sizeof(h->report));
    flush(h->td, sizeof(*h->td));
    h->qh->el = phys(h->td);
    flush(h->qh, sizeof(*h->qh));
}

static void add_hid(Hc *hc, int addr, int low, int kind, int ep, int mps) {
    if (hid_n >= MAX_HID || !ep) return;
    Hid *h = &hids[hid_n];
    memset(h, 0, sizeof(*h));
    h->qh = alloc_align(sizeof(Qh), 16);
    h->td = alloc_align(sizeof(Td), 16);
    if (!h->qh || !h->td) return;
    h->hc = hc;
    h->addr = (uint8_t)addr;
    h->ep = (uint8_t)(ep & 15);
    h->kind = (uint8_t)kind;
    h->low = (uint8_t)low;
    h->mps = (uint8_t)(mps > 8 ? 8 : mps);
    if (!h->mps) h->mps = 8;
    h->qh->link = 1;
    h->qh->el = 1;
    hid_n++;
    serial_write(kind == 1 ? "UHCI: keyboard\n" :
                 kind == 3 ? "UHCI: tablet\n" : "UHCI: mouse\n");
}

static void enum_device(Hc *hc, int low, int depth);

static void enum_hub(Hc *hc, int addr, int low, int mps, int cfg, int depth) {
    uint8_t hd[9];
    if (depth > 2) return;
    if (ctrl(hc, addr, low, mps, 0x00, 9, (uint16_t)cfg, 0, 0, 0)) return;
    if (ctrl(hc, addr, low, mps, 0xA0, 6, 0x2900, 0, hd, 9)) return;
    int ports = hd[2];
    int wait = hd[5] * 2;
    if (ports < 1) return;
    if (ports > 8) ports = 8;
    if (wait < 50) wait = 50;
    if (wait > 200) wait = 200;
    for (int p = 1; p <= ports; p++)
        ctrl(hc, addr, low, mps, 0x23, 3, 8, (uint16_t)p, 0, 0);
    timer_wait_ms(wait);
    for (int p = 1; p <= ports; p++) {
        uint8_t st[4];
        if (ctrl(hc, addr, low, mps, 0xA3, 0, 0, (uint16_t)p, st, 4)) continue;
        if ((st[0] & 1) == 0) continue;
        ctrl(hc, addr, low, mps, 0x23, 3, 4, (uint16_t)p, 0, 0);
        int enabled = 0;
        for (int t = 0; t < 20; t++) {
            timer_wait_ms(10);
            if (ctrl(hc, addr, low, mps, 0xA3, 0, 0, (uint16_t)p, st, 4)) break;
            if ((st[0] & 0x10) == 0 && (st[0] & 0x01)) { enabled = st[0] & 0x02; break; }
        }
        ctrl(hc, addr, low, mps, 0x23, 1, 20, (uint16_t)p, 0, 0);
        if (!enabled) continue;
        int child_low = (st[1] & 0x02) != 0;
        enum_device(hc, child_low, depth + 1);
    }
}

static void enum_device(Hc *hc, int low, int depth) {
    uint8_t desc[18];
    int mps = 8;
    if (depth > 3) return;
    if (ctrl(hc, 0, low, 8, 0x80, 6, 0x0100, 0, desc, 8)) return;
    if (desc[7] == 8 || desc[7] == 16 || desc[7] == 32 || desc[7] == 64) mps = desc[7];
    int addr = hc->next_addr++;
    if (addr > 127) return;
    if (ctrl(hc, 0, low, 8, 0x00, 5, (uint16_t)addr, 0, 0, 0)) return;
    timer_wait_ms(10);
    if (ctrl(hc, addr, low, mps, 0x80, 6, 0x0100, 0, desc, 18)) return;
    if (ctrl(hc, addr, low, mps, 0x80, 6, 0x0200, 0, cfgbuf, 9)) return;
    int total = cfgbuf[2] | (cfgbuf[3] << 8);
    if (total < 9) return;
    if (total > (int)sizeof(cfgbuf)) total = (int)sizeof(cfgbuf);
    if (ctrl(hc, addr, low, mps, 0x80, 6, 0x0200, 0, cfgbuf, total)) return;
    int cfg = cfgbuf[5];
    int devclass = desc[4];

    uint8_t ifn[6], ifc[6], ifs[6], ifp[6], ife[6];
    uint16_t ifm[6], ifr[6];
    int n = 0;
    int cur = -1;
    for (int off = 0; off + 2 <= total; ) {
        int dl = cfgbuf[off];
        int dt = cfgbuf[off + 1];
        if (dl < 2 || off + dl > total) break;
        if (dt == 4 && dl >= 9) {
            cur = -1;
            if (n < 6) {
                cur = n++;
                ifn[cur] = cfgbuf[off + 2];
                ifc[cur] = cfgbuf[off + 5];
                ifs[cur] = cfgbuf[off + 6];
                ifp[cur] = cfgbuf[off + 7];
                ife[cur] = 0;
                ifm[cur] = 8;
                ifr[cur] = 0;
            }
        } else if (dt == 0x21 && dl >= 9 && cur >= 0) {
            for (int k = 0; k < cfgbuf[off + 5] && 6 + k * 3 + 2 < dl; k++) {
                if (cfgbuf[off + 6 + k * 3] == 0x22) {
                    ifr[cur] = (uint16_t)(cfgbuf[off + 7 + k * 3] |
                                          (cfgbuf[off + 8 + k * 3] << 8));
                    break;
                }
            }
        } else if (dt == 5 && dl >= 7 && cur >= 0 && !ife[cur]) {
            uint8_t eaddr = cfgbuf[off + 2];
            uint8_t attr = cfgbuf[off + 3];
            if ((eaddr & 0x80) && (attr & 3) == 3) {
                ife[cur] = eaddr;
                ifm[cur] = (uint16_t)(cfgbuf[off + 4] | (cfgbuf[off + 5] << 8));
            }
        }
        off += dl;
    }

    int hub = devclass == 9;
    for (int i = 0; i < n && !hub; i++) if (ifc[i] == 9) hub = 1;
    if (hub) {
        enum_hub(hc, addr, low, mps, cfg, depth);
        return;
    }

    int armed = 0;
    for (int i = 0; i < n; i++) {
        if (ifc[i] != 3 || !ife[i]) continue;
        int kind = 0;
        if (ifs[i] == 1 && ifp[i] == 1) kind = 1;
        else if (ifs[i] == 1 && ifp[i] == 2) kind = 2;
        else {
            int rlen = ifr[i];
            if (rlen < 4) continue;
            if (rlen > (int)sizeof(rdesc)) rlen = (int)sizeof(rdesc);
            if (ctrl(hc, addr, low, mps, 0x81, 6, 0x2200, ifn[i], rdesc, rlen)) continue;
            if (!looks_tablet(rdesc, rlen)) continue;
            kind = 3;
        }
        if (!armed) {
            if (ctrl(hc, addr, low, mps, 0x00, 9, (uint16_t)cfg, 0, 0, 0)) return;
            armed = 1;
        }
        if (kind != 3) {
            ctrl(hc, addr, low, mps, 0x21, 0x0B, 0, ifn[i], 0, 0);
            ctrl(hc, addr, low, mps, 0x21, 0x0A, 0, ifn[i], 0, 0);
        }
        add_hid(hc, addr, low, kind, ife[i], ifm[i] ? ifm[i] : 8);
    }
}

static int reset_port(Hc *hc, int port, int *low) {
    int reg = 0x10 + port * 2;
    uint16_t v = ur(hc, reg);
    if ((v & 1) == 0) return -1;
    uw(hc, reg, 0x0200);
    timer_wait_ms(50);
    uw(hc, reg, 0);
    timer_wait_ms(10);
    for (int i = 0; i < 10; i++) {
        v = ur(hc, reg);
        if ((v & 0x0005) == 0x0005) break;
        uw(hc, reg, 0x0004);
        timer_wait_ms(5);
    }
    v = ur(hc, reg);
    if ((v & 1) == 0) return -1;
    if ((v & 4) == 0) return -1;
    *low = (v & 0x0100) != 0;
    uw(hc, reg, (uint16_t)(0x0004 | 0x000A));
    timer_wait_ms(10);
    return 0;
}

static void start_hc(int bus, int dev, int fn) {
    if (hc_n >= MAX_HC) return;
    uint32_t bar = pci_read(bus, dev, fn, 0x20);
    serial_write("UHCI: bar ");
    serial_hex32(bar);
    serial_write("\n");
    if ((bar & 1u) == 0) return;
    if ((bar & ~0x1Fu) < 0x100u) {
        pci_write(bus, dev, fn, 0x20, 0xC001u);
        bar = pci_read(bus, dev, fn, 0x20);
        serial_write("UHCI: assigned ");
        serial_hex32(bar);
        serial_write("\n");
        if ((bar & ~0x1Fu) < 0x100u) return;
    }
    uint16_t cmd = (uint16_t)pci_read(bus, dev, fn, 4);
    pci_write16(bus, dev, fn, 4, (uint16_t)(cmd | 0x05u));

    Hc *hc = &hcs[hc_n];
    memset(hc, 0, sizeof(*hc));
    hc->io = (uint16_t)(bar & ~0x1Fu);
    hc->next_addr = 1;
    hc->frame = alloc_align(1024u * 4u, 4096);
    hc->cqh = alloc_align(sizeof(Qh), 16);
    hc->td = alloc_align(sizeof(Td) * 4u, 16);
    hc->buf = alloc_align(512, 64);
    if (!hc->frame || !hc->cqh || !hc->td || !hc->buf) return;
    hc->cqh->link = 1;
    hc->cqh->el = 1;
    for (int i = 0; i < 1024; i++) hc->frame[i] = phys(hc->cqh) | 2u;
    flush(hc->frame, 4096);
    flush(hc->cqh, sizeof(Qh));

    uw(hc, 0, 0x0002);
    for (int i = 0; i < 50 && (ur(hc, 0) & 2); i++) timer_wait_ms(1);
    uw(hc, 2, 0x00FF);
    uw(hc, 4, 0);
    outl((uint16_t)(hc->io + 8), phys(hc->frame));
    uw(hc, 0, 0x00C1);
    timer_wait_ms(2);
    if (ur(hc, 2) & 0x20) {
        serial_write("UHCI: halted\n");
        return;
    }
    hc_n++;
    serial_write("UHCI: io ");
    serial_hex32(hc->io);
    serial_write("\n");
    for (int p = 0; p < 2; p++) {
        int low = 0;
        if (reset_port(hc, p, &low)) continue;
        enum_device(hc, low, 0);
    }
    uint32_t link = 1;
    for (int i = hid_n - 1; i >= 0; i--) {
        if (hids[i].hc != hc) continue;
        hids[i].qh->link = link;
        link = phys(hids[i].qh) | 2u;
        arm(&hids[i]);
    }
    hc->cqh->link = link;
    hc->cqh->el = 1;
    flush(hc->cqh, sizeof(Qh));
}

void uhci_init(void) {
    hc_n = 0;
    hid_n = 0;
    for (int bus = 0; bus < 8 && hc_n < MAX_HC; bus++) {
        for (int dev = 0; dev < 32 && hc_n < MAX_HC; dev++) {
            for (int fn = 0; fn < 8; fn++) {
                uint32_t id = pci_read(bus, dev, fn, 0);
                if (id == 0xFFFFFFFFu || id == 0) {
                    if (fn == 0) break;
                    continue;
                }
                uint32_t cls = pci_read(bus, dev, fn, 8);
                if ((uint8_t)(cls >> 24) == 0x0C && (uint8_t)(cls >> 16) == 0x03 &&
                    (uint8_t)(cls >> 8) == 0x00)
                    start_hc(bus, dev, fn);
                if (fn == 0 && !(pci_read(bus, dev, 0, 0x0C) & 0x00800000u)) break;
            }
        }
    }
    if (!hc_n) serial_write("UHCI: none\n");
}

void uhci_poll(void) {
    for (int i = 0; i < hid_n; i++) {
        Hid *h = &hids[i];
        if (!h->td || !h->qh) continue;
        flush(h->td, sizeof(*h->td));
        if (h->td->sts & TD_ACTIVE) continue;
        if (h->td->sts & TD_ERR) {
            h->toggle ^= 1;
            arm(h);
            continue;
        }
        flush(h->report, sizeof(h->report));
        int n = actual(h->td);
        if (h->kind == 1 && n >= 8) input_hid_keyboard(h->report, h->prev);
        else if (h->kind == 2 && n >= 3)
            input_post_mouse((int)(int8_t)h->report[1], (int)(int8_t)h->report[2], h->report[0] & 7);
        else if (h->kind == 3 && n >= 5) {
            int x = h->report[1] | (h->report[2] << 8);
            int y = h->report[3] | (h->report[4] << 8);
            int w = gfx_width() ? gfx_width() : 1;
            int ht = gfx_height() ? gfx_height() : 1;
            input_set_pointer((int)((uint32_t)x * (uint32_t)w / 32768u),
                              (int)((uint32_t)y * (uint32_t)ht / 32768u),
                              h->report[0] & 7);
        }
        h->toggle ^= 1;
        arm(h);
    }
}
