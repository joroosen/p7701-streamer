#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <strings.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Settings stay on the decoder. Stream addresses are not printed. */

#define URL_MAX 512
#define NAME_MAX 64
#define PASS_MAX 64
#define CAM_MAX 8
#define BODY_MAX 8192
#define PAGE_MAX 20480

struct cam {
    char name[NAME_MAX];
    char url[URL_MAX];
    int fill;
    int fill_set;
};

static char config_path[256] = "/tmp/p7701-player.url";
static char gst_bin[256] = "gst-launch-0.10";
static char work_dir[256] = "/usr/etc/dspcodecs";
static char log_path[256] = "/tmp/p7701-gst.log";
static struct cam cams[CAM_MAX];
static int cam_count;
static int selected;
static char url[URL_MAX];
static char camera_name[NAME_MAX];
static int url_set;
static int fill_screen;
static int autostart;
static int play_audio;
static int display_used;
static int boot_wait;
static int boot_tries;
static int boot_alive;
static int reblank_in;
static int overlay_left;
static int ip_wait;
static volatile sig_atomic_t player_pid;
static char audio_note[48] = "off";
static int fb_hidden;
static char status_msg[96] = "stopped";
static int listen_port = 8080;
static int background;
static char pass_salt[33];
static char pass_hash[65];
static int pass_set;
static char session_tok[33];
static char page_buf[PAGE_MAX];

struct outbuf {
    char *p;
    size_t n;
    size_t used;
};

struct form {
    char name[NAME_MAX];
    char url[URL_MAX];
    char p1[PASS_MAX + 1];
    char p2[PASS_MAX + 1];
    char password[PASS_MAX + 1];
    int fill;
    int autostart_flag;
    int audio_flag;
    int saw_fill;
    int saw_boot;
    int saw_audio;
    int saw_url;
    int id;
    int edit;
    int saw_id;
    int saw_edit;
};

static void set_status(const char *text)
{
    snprintf(status_msg, sizeof status_msg, "%s", text);
}

static int write_full(int fd, const char *buf, int n)
{
    int got = 0;

    while (got < n) {
        int w = write(fd, buf + got, (size_t)(n - got));
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        got += w;
    }
    return got;
}

static void bappend(struct outbuf *b, const char *fmt, ...)
{
    va_list ap;
    int w;

    if (b->used + 1 >= b->n)
        return;
    va_start(ap, fmt);
    w = vsnprintf(b->p + b->used, b->n - b->used, fmt, ap);
    va_end(ap);
    if (w < 0)
        return;
    if ((size_t)w >= b->n - b->used)
        b->used = b->n - 1;
    else
        b->used += (size_t)w;
}

static void fb_blank(int blank)
{
    int fd = open("/sys/class/graphics/fb0/blank", O_WRONLY);

    if (fd < 0)
        return;
    if (blank)
        write(fd, "1\n", 2);
    else
        write(fd, "0\n", 2);
    close(fd);
    fb_hidden = blank;
}

/* 8x8 glyphs, high bit on the left. 0-9 then a dot. */
static const unsigned char ip_glyph[11][8] = {
    {0x3c, 0x66, 0x6e, 0x76, 0x66, 0x66, 0x3c, 0x00},
    {0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x7e, 0x00},
    {0x3c, 0x66, 0x06, 0x0c, 0x30, 0x60, 0x7e, 0x00},
    {0x3c, 0x66, 0x06, 0x1c, 0x06, 0x66, 0x3c, 0x00},
    {0x0c, 0x1c, 0x3c, 0x6c, 0x7e, 0x0c, 0x1e, 0x00},
    {0x7e, 0x60, 0x7c, 0x06, 0x06, 0x66, 0x3c, 0x00},
    {0x3c, 0x66, 0x60, 0x7c, 0x66, 0x66, 0x3c, 0x00},
    {0x7e, 0x66, 0x0c, 0x18, 0x18, 0x18, 0x18, 0x00},
    {0x3c, 0x66, 0x66, 0x3c, 0x66, 0x66, 0x3c, 0x00},
    {0x3c, 0x66, 0x66, 0x3e, 0x06, 0x66, 0x3c, 0x00},
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00}
};

static int link_local(uint32_t addr)
{
    return (ntohl(addr) >> 16) == 0xa9fe;
}

static int usable_addr(uint32_t addr)
{
    if (addr == 0 || (ntohl(addr) >> 24) == 127)
        return 0;
    return !link_local(addr);
}

/* Axis leaves 192.168.0.90 configured beside the address that was set. */
static int factory_addr(uint32_t addr)
{
    return ntohl(addr) == 0xc0a8005au;
}

/* Read every second until a real address exists. The factory address is
 * present from the first moment and must not be stored. Once another
 * address is seen it is kept, so a later 169.254 address cannot replace it.
 * A unit that really uses only the factory address is shown after 10 reads. */
static int local_ip(char *dst, size_t n)
{
    static char kept[INET_ADDRSTRLEN];
    static int looks;
    struct sockaddr_in *sin;
    uint32_t chosen = 0;
    uint32_t factory = 0;
    uint32_t addrs[8];
    int count = 0;
    int s;
    int remain;
    char buf[1024];
    struct ifconf ifc;
    struct ifreq *item;

    if (kept[0]) {
        snprintf(dst, n, "%s", kept);
        return 0;
    }
    s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0)
        return -1;
    memset(&ifc, 0, sizeof ifc);
    ifc.ifc_len = (int)sizeof buf;
    ifc.ifc_buf = buf;
    if (ioctl(s, SIOCGIFCONF, &ifc) == 0) {
        remain = ifc.ifc_len;
        item = ifc.ifc_req;
        while (remain >= (int)sizeof *item && count < 8) {
            sin = (struct sockaddr_in *)&item->ifr_addr;
            item++;
            remain -= (int)sizeof *item;
            if (sin->sin_family != AF_INET || !usable_addr(sin->sin_addr.s_addr))
                continue;
            if (factory_addr(sin->sin_addr.s_addr))
                factory = sin->sin_addr.s_addr;
            else
                addrs[count++] = sin->sin_addr.s_addr;
        }
    }
    close(s);
    looks++;
    if (count > 0)
        chosen = addrs[0];
    else if (factory && looks >= 10)
        chosen = factory;
    if (!chosen || !inet_ntop(AF_INET, &chosen, dst, (socklen_t)n))
        return -1;
    snprintf(kept, sizeof kept, "%s", dst);
    return 0;
}

static void fb_pixel(uint8_t *mem, size_t memlen,
    const struct fb_fix_screeninfo *fi, const struct fb_var_screeninfo *vi,
    int x, int y, unsigned rgb)
{
    unsigned bpp = vi->bits_per_pixel;
    unsigned rl;
    unsigned gl;
    unsigned bl;
    unsigned ro;
    unsigned go;
    unsigned bo;
    unsigned c;
    size_t off;

    if (x < 0 || y < 0)
        return;
    if ((unsigned)x >= vi->xres || (unsigned)y >= vi->yres)
        return;
    if (bpp == 15)
        bpp = 16;
    if (bpp != 16 && bpp != 32)
        return;
    rl = vi->red.length ? vi->red.length : (bpp == 32 ? 8 : 5);
    gl = vi->green.length ? vi->green.length : (bpp == 32 ? 8 : 6);
    bl = vi->blue.length ? vi->blue.length : 5;
    ro = vi->red.length ? vi->red.offset : (bpp == 32 ? 16 : 11);
    go = vi->green.length ? vi->green.offset : (bpp == 32 ? 8 : 5);
    bo = vi->blue.length ? vi->blue.offset : 0;
    if (rl > 8 || gl > 8 || bl > 8)
        return;
    c = (((rgb >> 16) & 0xff) >> (8 - rl)) << ro;
    c |= (((rgb >> 8) & 0xff) >> (8 - gl)) << go;
    c |= ((rgb & 0xff) >> (8 - bl)) << bo;
    if (vi->transp.length && vi->transp.length < 16)
        c |= ((1u << vi->transp.length) - 1u) << vi->transp.offset;
    y += (int)vi->yoffset;
    x += (int)vi->xoffset;
    if (x < 0 || y < 0)
        return;
    off = (size_t)y * fi->line_length + (size_t)x * (bpp / 8);
    if (off + bpp / 8 > memlen)
        return;
    if (bpp == 16) {
        uint16_t w = (uint16_t)c;
        memcpy(mem + off, &w, 2);
    } else {
        uint32_t w = c;
        memcpy(mem + off, &w, 4);
    }
}

/* fb2 is the blend mask when it is a 4-bit attribute window. Zero shows
 * the video. 7 shows the text layer. Returns 1 when that mask is in use. */
static int attr_text(int x, int y, int w, int h, unsigned screen_w, unsigned screen_h)
{
    struct fb_fix_screeninfo fi;
    struct fb_var_screeninfo vi;
    uint8_t *mem;
    int fd;
    int row;
    int blankfd;
    unsigned yy;

    fd = open("/dev/fb2", O_RDWR);
    if (fd < 0)
        return 0;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &fi) != 0 ||
        ioctl(fd, FBIOGET_VSCREENINFO, &vi) != 0 ||
        vi.bits_per_pixel != 4 || fi.line_length == 0 ||
        vi.xres + 32 < screen_w || vi.yres + 32 < screen_h) {
        close(fd);
        return 0;
    }
    mem = mmap(NULL, fi.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
        close(fd);
        return 0;
    }
    for (yy = 0; yy < vi.yres && yy < 4096; yy++) {
        size_t off = ((size_t)yy + vi.yoffset) * fi.line_length;
        size_t width = (size_t)vi.xres / 2;

        if (off >= fi.smem_len)
            break;
        if (off + width > fi.smem_len)
            width = fi.smem_len - off;
        memset(mem + off, 0, width);
    }
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    for (row = y; row < y + h && row < (int)vi.yres; row++) {
        int col;

        for (col = x; col < x + w && col < (int)vi.xres; col++) {
            size_t off = ((size_t)row + vi.yoffset) * fi.line_length + (size_t)col / 2;
            unsigned char bit;

            if (off >= fi.smem_len)
                continue;
            bit = (col & 1) ? 0xf0 : 0x0f;
            mem[off] = (unsigned char)((mem[off] & (unsigned char)~bit) | (unsigned char)((col & 1) ? 0x70 : 0x07));
        }
    }
    munmap(mem, fi.smem_len);
    close(fd);
    blankfd = open("/sys/class/graphics/fb2/blank", O_WRONLY);
    if (blankfd >= 0) {
        write(blankfd, "0\n", 2);
        close(blankfd);
    }
    return 1;
}

/* Draw the decoder address on the text layer. The layer covers the video,
 * so once the picture is playing it is hidden unless the blend mask can
 * keep only the address visible. */
static void show_ip(void)
{
    static int logged;
    char ip[INET_ADDRSTRLEN];
    struct fb_fix_screeninfo fi;
    struct fb_var_screeninfo vi;
    uint8_t *mem;
    int fd;
    int scale = 4;
    int x0 = 24;
    int y0 = 24;
    int n;
    int i;
    int gw;
    int gh;
    int over_video;

    if (local_ip(ip, sizeof ip) != 0) {
        if (player_pid > 0)
            fb_blank(1);
        return;
    }
    fd = open("/dev/fb0", O_RDWR);
    if (fd < 0)
        return;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &fi) != 0 ||
        ioctl(fd, FBIOGET_VSCREENINFO, &vi) != 0 ||
        fi.smem_len == 0) {
        close(fd);
        return;
    }
    if (!logged) {
        fprintf(stderr, "fb0 %ux%u %u bpp\n", vi.xres, vi.yres, vi.bits_per_pixel);
        logged = 1;
    }
    if (vi.bits_per_pixel != 15 && vi.bits_per_pixel != 16 && vi.bits_per_pixel != 32) {
        close(fd);
        return;
    }
    mem = mmap(NULL, fi.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
        close(fd);
        return;
    }
    n = (int)strlen(ip);
    /* Clear a full address width, so a shorter address erases the previous one. */
    gw = 15 * (8 * scale + scale) + 16;
    gh = 8 * scale + 16;
    over_video = player_pid > 0;
    if (over_video && !attr_text(x0 - 8, y0 - 8, gw, gh, vi.xres, vi.yres)) {
        /* The text layer is opaque. Hide it so the picture is not black. */
        munmap(mem, fi.smem_len);
        close(fd);
        fb_blank(1);
        return;
    }
    fb_blank(0);
    for (i = 0; i < gh; i++) {
        int x;
        for (x = 0; x < gw; x++)
            fb_pixel(mem, fi.smem_len, &fi, &vi, x0 - 8 + x, y0 - 8 + i, 0x001830);
    }
    for (i = 0; i < n; i++) {
        int g;
        int row;
        const unsigned char *bits;

        if (ip[i] >= '0' && ip[i] <= '9')
            g = ip[i] - '0';
        else if (ip[i] == '.')
            g = 10;
        else
            continue;
        bits = ip_glyph[g];
        for (row = 0; row < 8; row++) {
            int col;
            for (col = 0; col < 8; col++) {
                int sy;
                int sx;
                unsigned rgb = (bits[row] & (0x80 >> col)) ? 0xffffff : 0x001830;
                for (sy = 0; sy < scale; sy++) {
                    for (sx = 0; sx < scale; sx++) {
                        fb_pixel(mem, fi.smem_len, &fi, &vi,
                            x0 + i * (8 * scale + scale) + col * scale + sx,
                            y0 + row * scale + sy, rgb);
                    }
                }
            }
        }
    }
    munmap(mem, fi.smem_len);
    close(fd);
}

static int hex_nibble(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void url_decode(char *s)
{
    char *r = s;
    char *w = s;

    while (*r) {
        if (*r == '+') {
            *w++ = ' ';
            r++;
        } else if (*r == '%') {
            int hi = hex_nibble((unsigned char)r[1]);
            int lo = hex_nibble((unsigned char)r[2]);
            if (hi >= 0 && lo >= 0) {
                *w++ = (char)(hi * 16 + lo);
                r += 3;
            } else {
                *w++ = *r++;
            }
        } else {
            *w++ = *r++;
        }
    }
    *w = 0;
}

static int same_mem(const char *a, const char *b)
{
    size_t i;
    size_t na = strlen(a);
    size_t nb = strlen(b);
    size_t n = na > nb ? na : nb;
    unsigned diff = (unsigned)(na ^ nb);

    for (i = 0; i < n; i++) {
        unsigned char ca = i < na ? (unsigned char)a[i] : 0;
        unsigned char cb = i < nb ? (unsigned char)b[i] : 0;
        diff |= (unsigned)(ca ^ cb);
    }
    return diff == 0;
}

static int url_allowed(const char *s)
{
    const unsigned char *p;

    if (strncmp(s, "rtsp://", 7) != 0)
        return 0;
    if (strlen(s) < 12 || strlen(s) >= URL_MAX)
        return 0;
    for (p = (const unsigned char *)s; *p; p++) {
        if (*p <= 32 || *p >= 127)
            return 0;
    }
    return 1;
}

static int name_allowed(const char *s)
{
    const unsigned char *p;
    int any = 0;

    if (strlen(s) < 1 || strlen(s) >= NAME_MAX)
        return 0;
    for (p = (const unsigned char *)s; *p; p++) {
        if (*p == ' ')
            continue;
        if (*p < 32 || *p >= 127 || *p == '|')
            return 0;
        any = 1;
    }
    return any;
}

static int pass_allowed(const char *s)
{
    const unsigned char *p;
    size_t n = strlen(s);

    if (n < 8 || n > PASS_MAX)
        return 0;
    for (p = (const unsigned char *)s; *p; p++) {
        if (*p < 32 || *p >= 127)
            return 0;
    }
    return 1;
}

static uint32_t rotr(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static void sha256(const unsigned char *msg, size_t len, unsigned char out[32])
{
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
        0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
    };
    uint32_t h0 = 0x6a09e667, h1 = 0xbb67ae85, h2 = 0x3c6ef372, h3 = 0xa54ff53a;
    uint32_t h4 = 0x510e527f, h5 = 0x9b05688c, h6 = 0x1f83d9ab, h7 = 0x5be0cd19;
    unsigned char block[64];
    size_t off = 0;
    uint64_t bits = (uint64_t)len * 8;
    int first_pad = 1;
    int i;

    while (first_pad || off < len) {
        size_t n = 0;
        uint32_t w[64];
        uint32_t a, b, c, d, e, f, g, h;

        memset(block, 0, sizeof block);
        if (off < len) {
            n = len - off;
            if (n > 64)
                n = 64;
            memcpy(block, msg + off, n);
            off += n;
        }
        if (n < 64 && first_pad) {
            block[n] = 0x80;
            first_pad = 0;
        }
        if (!first_pad && n < 56) {
            for (i = 0; i < 8; i++)
                block[63 - i] = (unsigned char)(bits >> (8 * i));
            off = len;
        } else if (!first_pad && off >= len) {
            off = len;
        }
        for (i = 0; i < 16; i++) {
            w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
                ((uint32_t)block[i * 4 + 2] << 8) | block[i * 4 + 3];
        }
        for (i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        a = h0; b = h1; c = h2; d = h3; e = h4; f = h5; g = h6; h = h7;
        for (i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = h + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e; h5 += f; h6 += g; h7 += h;
        if (!first_pad && n >= 56)
            continue;
        if (off >= len && !first_pad && n < 56)
            break;
        if (off >= len && first_pad)
            continue;
    }
    {
        uint32_t hs[8];
        hs[0] = h0; hs[1] = h1; hs[2] = h2; hs[3] = h3;
        hs[4] = h4; hs[5] = h5; hs[6] = h6; hs[7] = h7;
        for (i = 0; i < 8; i++) {
            out[i * 4] = (unsigned char)(hs[i] >> 24);
            out[i * 4 + 1] = (unsigned char)(hs[i] >> 16);
            out[i * 4 + 2] = (unsigned char)(hs[i] >> 8);
            out[i * 4 + 3] = (unsigned char)hs[i];
        }
    }
}

static void to_hex(const unsigned char *in, int n, char *out)
{
    static const char *hexd = "0123456789abcdef";
    int i;

    for (i = 0; i < n; i++) {
        out[i * 2] = hexd[in[i] >> 4];
        out[i * 2 + 1] = hexd[in[i] & 15];
    }
    out[n * 2] = 0;
}

static int from_hex(const char *s, unsigned char *out, int n)
{
    int i;

    if ((int)strlen(s) != n * 2)
        return -1;
    for (i = 0; i < n; i++) {
        int hi = hex_nibble((unsigned char)s[i * 2]);
        int lo = hex_nibble((unsigned char)s[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

static int random_bytes(unsigned char *buf, int n)
{
    int fd = open("/dev/urandom", O_RDONLY);
    int got = 0;

    if (fd < 0)
        return -1;
    while (got < n) {
        int r = read(fd, buf + got, (size_t)(n - got));
        if (r < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return -1;
        }
        if (r == 0) {
            close(fd);
            return -1;
        }
        got += r;
    }
    close(fd);
    return 0;
}

static void hash_password(const char *salt_hex, const char *password, char out[65])
{
    unsigned char salt[16];
    unsigned char msg[16 + PASS_MAX];
    unsigned char dig[32];
    size_t n = strlen(password);

    memset(salt, 0, sizeof salt);
    from_hex(salt_hex, salt, 16);
    memcpy(msg, salt, 16);
    memcpy(msg + 16, password, n);
    sha256(msg, 16 + n, dig);
    to_hex(dig, 32, out);
}

static int password_ok(const char *password)
{
    char dig[65];

    if (!pass_set || !pass_allowed(password))
        return 0;
    hash_password(pass_salt, password, dig);
    return same_mem(dig, pass_hash);
}

static void sync_active(void)
{
    if (selected < 0 || selected >= cam_count) {
        url[0] = 0;
        camera_name[0] = 0;
        url_set = 0;
        return;
    }
    snprintf(url, sizeof url, "%s", cams[selected].url);
    snprintf(camera_name, sizeof camera_name, "%s", cams[selected].name);
    url_set = url_allowed(url);
    fill_screen = cams[selected].fill ? 1 : 0;
}

static int save_config(void)
{
    char tmp_path[280];
    char line[URL_MAX + NAME_MAX + 16];
    int fd;
    int i;

    snprintf(tmp_path, sizeof tmp_path, "%s.new", config_path);
    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return -1;
    if (pass_set) {
        snprintf(line, sizeof line, "salt=%s\n", pass_salt);
        if (write_full(fd, line, (int)strlen(line)) < 0)
            goto fail;
        snprintf(line, sizeof line, "pass=%s\n", pass_hash);
        if (write_full(fd, line, (int)strlen(line)) < 0)
            goto fail;
    }
    snprintf(line, sizeof line, "fill=%d\nautostart=%d\naudio=%d\nselected=%d\n",
        fill_screen ? 1 : 0, autostart ? 1 : 0, play_audio ? 1 : 0, selected);
    if (write_full(fd, line, (int)strlen(line)) < 0)
        goto fail;
    for (i = 0; i < cam_count; i++) {
        if (write_full(fd, "cam=", 4) < 0)
            goto fail;
        if (write_full(fd, cams[i].name, (int)strlen(cams[i].name)) < 0)
            goto fail;
        if (write_full(fd, cams[i].fill ? "|1|" : "|0|", 3) < 0)
            goto fail;
        if (write_full(fd, cams[i].url, (int)strlen(cams[i].url)) < 0)
            goto fail;
        if (write_full(fd, "\n", 1) < 0)
            goto fail;
    }
    close(fd);
    if (rename(tmp_path, config_path) != 0)
        return -1;
    return 0;
fail:
    close(fd);
    return -1;
}

static void add_cam(const char *name, const char *cam_url, int fill, int fill_set)
{
    if (cam_count >= CAM_MAX || !name_allowed(name) || !url_allowed(cam_url))
        return;
    snprintf(cams[cam_count].name, NAME_MAX, "%s", name);
    snprintf(cams[cam_count].url, URL_MAX, "%s", cam_url);
    cams[cam_count].fill = fill ? 1 : 0;
    cams[cam_count].fill_set = fill_set ? 1 : 0;
    cam_count++;
}

static int load_config(void)
{
    FILE *f = fopen(config_path, "r");
    char line[URL_MAX + NAME_MAX + 32];
    char legacy_name[NAME_MAX];
    char legacy_url[URL_MAX];
    int have_name = 0;
    int have_url = 0;
    int i;

    cam_count = 0;
    selected = 0;
    fill_screen = 0;
    autostart = 0;
    play_audio = 0;
    pass_set = 0;
    pass_salt[0] = 0;
    pass_hash[0] = 0;
    legacy_name[0] = 0;
    legacy_url[0] = 0;
    if (!f)
        return 0;
    while (fgets(line, sizeof line, f)) {
        char *eq;
        char *bar;

        line[strcspn(line, "\r\n")] = 0;
        if (strncmp(line, "rtsp://", 7) == 0) {
            if (url_allowed(line)) {
                memcpy(legacy_url, line, strlen(line) + 1);
                have_url = 1;
            }
            continue;
        }
        eq = strchr(line, '=');
        if (!eq)
            continue;
        *eq++ = 0;
        if (strcmp(line, "salt") == 0 && strlen(eq) == 32)
            snprintf(pass_salt, sizeof pass_salt, "%s", eq);
        else if (strcmp(line, "pass") == 0 && strlen(eq) == 64)
            snprintf(pass_hash, sizeof pass_hash, "%s", eq);
        else if (strcmp(line, "fill") == 0)
            fill_screen = eq[0] == '1';
        else if (strcmp(line, "autostart") == 0)
            autostart = eq[0] == '1';
        else if (strcmp(line, "audio") == 0)
            play_audio = eq[0] == '1';
        else if (strcmp(line, "selected") == 0)
            selected = atoi(eq);
        else if (strcmp(line, "name") == 0 && name_allowed(eq)) {
            snprintf(legacy_name, sizeof legacy_name, "%s", eq);
            have_name = 1;
        } else if (strcmp(line, "url") == 0 && url_allowed(eq)) {
            snprintf(legacy_url, sizeof legacy_url, "%s", eq);
            have_url = 1;
        } else if (strcmp(line, "cam") == 0) {
            bar = strchr(eq, '|');
            if (!bar)
                continue;
            *bar++ = 0;
            if ((bar[0] == '0' || bar[0] == '1') && bar[1] == '|')
                add_cam(eq, bar + 2, bar[0] == '1', 1);
            else
                add_cam(eq, bar, 0, 0);
        }
    }
    fclose(f);
    if (cam_count == 0 && have_url)
        add_cam(have_name ? legacy_name : "Camera", legacy_url, 0, 0);
    for (i = 0; i < cam_count; i++) {
        if (!cams[i].fill_set)
            cams[i].fill = fill_screen;
    }
    if (selected < 0 || selected >= cam_count)
        selected = 0;
    pass_set = pass_salt[0] && pass_hash[0];
    snprintf(audio_note, sizeof audio_note, "%s", play_audio ? "on" : "off");
    sync_active();
    return 1;
}

static void html_escape(const char *src, char *out, size_t outlen, int quotes)
{
    size_t used = 0;

    out[0] = 0;
    while (*src && used + 6 < outlen) {
        const char *rep = NULL;
        if (*src == '&')
            rep = "&amp;";
        else if (*src == '<')
            rep = "&lt;";
        else if (*src == '>')
            rep = "&gt;";
        else if (quotes && *src == '"')
            rep = "&quot;";
        if (rep) {
            size_t n = strlen(rep);
            memcpy(out + used, rep, n);
            used += n;
        } else {
            out[used++] = *src;
        }
        src++;
    }
    out[used] = 0;
}

static void redact_url(const char *src, char *out, size_t outlen)
{
    const char *scheme = strstr(src, "://");
    const char *at;

    if (!scheme) {
        snprintf(out, outlen, "(none)");
        return;
    }
    at = strchr(scheme + 3, '@');
    if (!at) {
        snprintf(out, outlen, "%s", src);
        return;
    }
    snprintf(out, outlen, "rtsp://%s", at + 1);
}

static void form_read(char *body, struct form *f)
{
    char *p = body;

    memset(f, 0, sizeof *f);
    f->edit = -1;
    while (p && *p) {
        char *amp = strchr(p, '&');
        char *eq;
        if (amp)
            *amp = 0;
        eq = strchr(p, '=');
        if (eq) {
            *eq = 0;
            url_decode(p);
            url_decode(eq + 1);
            if (strcmp(p, "name") == 0 && strlen(eq + 1) < NAME_MAX)
                snprintf(f->name, sizeof f->name, "%s", eq + 1);
            else if (strcmp(p, "url") == 0 && strlen(eq + 1) < URL_MAX) {
                snprintf(f->url, sizeof f->url, "%s", eq + 1);
                f->saw_url = 1;
            } else if (strcmp(p, "p1") == 0 && strlen(eq + 1) <= PASS_MAX)
                snprintf(f->p1, sizeof f->p1, "%s", eq + 1);
            else if (strcmp(p, "p2") == 0 && strlen(eq + 1) <= PASS_MAX)
                snprintf(f->p2, sizeof f->p2, "%s", eq + 1);
            else if (strcmp(p, "password") == 0 && strlen(eq + 1) <= PASS_MAX)
                snprintf(f->password, sizeof f->password, "%s", eq + 1);
            else if (strcmp(p, "fill") == 0) {
                f->fill = 1;
                f->saw_fill = 1;
            } else if (strcmp(p, "autostart") == 0) {
                f->autostart_flag = 1;
                f->saw_boot = 1;
            } else if (strcmp(p, "audio") == 0) {
                f->audio_flag = 1;
                f->saw_audio = 1;
            } else if (strcmp(p, "id") == 0) {
                f->id = atoi(eq + 1);
                f->saw_id = 1;
            } else if (strcmp(p, "edit") == 0) {
                f->edit = atoi(eq + 1);
                f->saw_edit = 1;
            }
        }
        p = amp ? amp + 1 : NULL;
    }
}

static int player_alive(void)
{
    int status;
    pid_t got;

    if (player_pid <= 0)
        return 0;
    got = waitpid((pid_t)player_pid, &status, WNOHANG);
    if (got == 0)
        return 1;
    if (got < 0) {
        player_pid = 0;
        return 0;
    }
    if (got == (pid_t)player_pid) {
        player_pid = 0;
        if (fb_hidden)
            fb_blank(0);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
            set_status("stopped");
        else
            set_status("player stopped");
    }
    return 0;
}

static int resolve_gst(char *out, size_t outlen)
{
    const char *dirs[] = { "/usr/bin/", "/bin/", "/usr/local/bin/", NULL };
    int i;

    if (gst_bin[0] == '/') {
        snprintf(out, outlen, "%s", gst_bin);
        return access(out, X_OK) == 0;
    }
    for (i = 0; dirs[i]; i++) {
        snprintf(out, outlen, "%s%s", dirs[i], gst_bin);
        if (access(out, X_OK) == 0)
            return 1;
    }
    return 0;
}

static void set_audio_note(const char *text)
{
    snprintf(audio_note, sizeof audio_note, "%s", text);
}

static int b64_encode(const unsigned char *in, int n, char *out, int outlen)
{
    static const char tab[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int i = 0;
    int o = 0;

    while (i < n) {
        int v = in[i++] << 16;
        int pad = 2;

        if (i < n) {
            v |= in[i++] << 8;
            pad = 1;
        }
        if (i < n) {
            v |= in[i++];
            pad = 0;
        }
        if (o + 5 > outlen)
            return -1;
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = pad == 2 ? '=' : tab[(v >> 6) & 63];
        out[o++] = pad >= 1 ? '=' : tab[v & 63];
    }
    out[o] = 0;
    return o;
}

static int hex_val(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void pct_decode(char *s)
{
    char *r = s;
    char *w = s;

    while (*r) {
        int h;
        int l;

        h = hex_val((unsigned char)r[1]);
        l = hex_val((unsigned char)r[2]);
        if (r[0] == '%' && h >= 0 && l >= 0) {
            *w++ = (char)((h << 4) | l);
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = 0;
}

static int rtsp_split(const char *url, char *host, int hostlen, int *port,
    char *path, int pathlen, char *user, int userlen, char *pass, int passlen)
{
    const char *p;
    const char *at;
    const char *slash;
    const char *colon;
    const char *q;
    int n;

    if (strncmp(url, "rtsp://", 7) != 0)
        return -1;
    p = url + 7;
    at = strrchr(p, '@');
    user[0] = 0;
    pass[0] = 0;
    if (at) {
        colon = NULL;
        for (q = p; q < at; q++) {
            if (*q == ':') {
                colon = q;
                break;
            }
        }
        if (colon) {
            n = (int)(colon - p);
            if (n >= userlen || (int)(at - colon - 1) >= passlen)
                return -1;
            memcpy(user, p, (size_t)n);
            user[n] = 0;
            n = (int)(at - colon - 1);
            memcpy(pass, colon + 1, (size_t)n);
            pass[n] = 0;
        } else {
            n = (int)(at - p);
            if (n >= userlen)
                return -1;
            memcpy(user, p, (size_t)n);
            user[n] = 0;
        }
        pct_decode(user);
        pct_decode(pass);
        p = at + 1;
    }
    slash = strchr(p, '/');
    if (!slash || slash == p)
        return -1;
    colon = NULL;
    for (q = p; q < slash; q++) {
        if (*q == ':')
            colon = q;
    }
    *port = 554;
    if (colon) {
        n = (int)(colon - p);
        if (n <= 0 || n >= hostlen)
            return -1;
        memcpy(host, p, (size_t)n);
        host[n] = 0;
        *port = atoi(colon + 1);
        if (*port < 1 || *port > 65535)
            return -1;
    } else {
        n = (int)(slash - p);
        if (n <= 0 || n >= hostlen)
            return -1;
        memcpy(host, p, (size_t)n);
        host[n] = 0;
    }
    if ((int)strlen(slash) >= pathlen)
        return -1;
    snprintf(path, (size_t)pathlen, "%s", slash);
    return 0;
}

/* AUD_FAIL means the describe did not answer. The caller then tries AAC. */
enum {
    AUD_NONE = 0,
    AUD_AAC = 1,
    AUD_LATM = 2,
    AUD_G726 = 3,
    AUD_PCMU = 4,
    AUD_OTHER = 5,
    AUD_FAIL = -1
};

static int kind_from_name(const char *name, int *bitrate)
{
    if (!strcasecmp(name, "MPEG4-GENERIC"))
        return AUD_AAC;
    if (!strcasecmp(name, "MP4A-LATM"))
        return AUD_LATM;
    if (!strcasecmp(name, "PCMU"))
        return AUD_PCMU;
    if (!strncasecmp(name, "G726", 4)) {
        int rate = 32;

        if (name[4] == '-')
            rate = atoi(name + 5);
        if (rate == 24 || rate == 32 || rate == 40)
            rate *= 1000;
        if (rate != 24000 && rate != 32000 && rate != 40000)
            rate = 32000;
        *bitrate = rate;
        return AUD_G726;
    }
    return AUD_OTHER;
}

static int kind_from_sdp(const char *sdp, int *bitrate)
{
    int in_audio = 0;
    int saw_other = 0;
    int kind = AUD_NONE;
    const char *p = sdp;

    *bitrate = 32000;
    while (*p) {
        char line[160];
        const char *nl = strchr(p, '\n');
        int n = nl ? (int)(nl - p) : (int)strlen(p);
        const char *map;

        if (n >= (int)sizeof line)
            n = (int)sizeof line - 1;
        memcpy(line, p, (size_t)n);
        line[n] = 0;
        if (n > 0 && line[n - 1] == '\r')
            line[n - 1] = 0;
        if (!strncasecmp(line, "m=", 2))
            in_audio = !strncasecmp(line, "m=audio", 7);
        map = NULL;
        if (in_audio && !strncasecmp(line, "a=rtpmap:", 9)) {
            map = line + 9;
            while (*map && *map != ' ')
                map++;
            while (*map == ' ')
                map++;
            if (*map) {
                char name[40];
                int i = 0;

                while (map[i] && map[i] != '/' && i < (int)sizeof name - 1) {
                    name[i] = map[i];
                    i++;
                }
                name[i] = 0;
                kind = kind_from_name(name, bitrate);
                if (kind == AUD_OTHER)
                    saw_other = 1;
                else
                    return kind;
            }
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    if (kind == AUD_NONE && saw_other)
        return AUD_OTHER;
    return kind;
}

static const char *ci_find(const char *hay, const char *needle)
{
    size_t n = strlen(needle);

    while (*hay) {
        size_t i = 0;

        while (i < n && hay[i] &&
            tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == n)
            return hay;
        hay++;
    }
    return NULL;
}

static int __attribute__((unused)) describe_audio(int *bitrate)
{
    char host[64];
    char path[URL_MAX];
    char user[128];
    char pass[128];
    char req[URL_MAX + 512];
    char auth[400];
    char buf[4096];
    struct sockaddr_in addr;
    int port;
    int fd;
    int got;
    int i;
    const char *body;
    const char *mark;

    *bitrate = 32000;
    if (rtsp_split(url, host, (int)sizeof host, &port, path, (int)sizeof path,
            user, (int)sizeof user, pass, (int)sizeof pass) != 0)
        return AUD_FAIL;
    if (!inet_aton(host, &addr.sin_addr))
        return AUD_FAIL;
    auth[0] = 0;
    if (user[0]) {
        char raw[260];
        char coded[360];
        int n = snprintf(raw, sizeof raw, "%s:%s", user, pass);

        if (n < 0 || n >= (int)sizeof raw)
            return AUD_FAIL;
        if (b64_encode((const unsigned char *)raw, n, coded, (int)sizeof coded) < 0)
            return AUD_FAIL;
        snprintf(auth, sizeof auth, "Authorization: Basic %s\r\n", coded);
    }
    i = snprintf(req, sizeof req,
        "DESCRIBE rtsp://%s:%d%s RTSP/1.0\r\n"
        "CSeq: 1\r\n"
        "Accept: application/sdp\r\n"
        "User-Agent: p7701\r\n"
        "%s"
        "\r\n",
        host, port, path, auth);
    if (i < 0 || i >= (int)sizeof req)
        return AUD_FAIL;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return AUD_FAIL;
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    {
        int flags = fcntl(fd, F_GETFL, 0);

        if (flags >= 0)
            fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0 &&
        errno != EINPROGRESS) {
        close(fd);
        return AUD_FAIL;
    }
    {
        fd_set wfds;
        struct timeval tv;
        int err = 0;
        socklen_t elen = sizeof err;

        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        tv.tv_sec = 3;
        tv.tv_usec = 0;
        if (select(fd + 1, NULL, &wfds, NULL, &tv) <= 0 ||
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            close(fd);
            return AUD_FAIL;
        }
    }
        if (flags >= 0)
            fcntl(fd, F_SETFL, flags);
    }
    if (write_full(fd, req, i) < 0) {
        close(fd);
        return AUD_FAIL;
    }
    got = 0;
    for (i = 0; i < 8 && got < (int)sizeof buf - 1; i++) {
        fd_set fds;
        struct timeval tv;
        int n;

        FD_ZERO(&fds);
        FD_SET(fd, &fds);
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        if (select(fd + 1, &fds, NULL, NULL, &tv) <= 0)
            break;
        n = read(fd, buf + got, sizeof buf - 1 - (size_t)got);
        if (n <= 0)
            break;
        got += n;
        buf[got] = 0;
        mark = strstr(buf, "\r\n\r\n");
        if (mark) {
            const char *lenp = ci_find(buf, "Content-Length:");
            int need = 0;

            if (lenp && lenp < mark)
                need = atoi(lenp + 15);
            if (got >= (int)(mark - buf) + 4 + need)
                break;
        }
    }
    close(fd);
    buf[got] = 0;
    if (strncmp(buf, "RTSP/1.0 200", 12) != 0)
        return AUD_FAIL;
    body = strstr(buf, "\r\n\r\n");
    if (!body)
        return AUD_FAIL;
    return kind_from_sdp(body + 4, bitrate);
}

static int start_player(void)
{
    pid_t pid;
    char location[URL_MAX + 16];
    char gst_path[512];
    char *argv[48];
    char *envp[4];
    int logfd;
    int argn;
    int with_audio;

    sync_active();
    if (player_alive()) {
        set_status("already playing");
        return 0;
    }
    if (!url_set) {
        set_status("address missing");
        return -1;
    }
    if (!resolve_gst(gst_path, sizeof gst_path)) {
        set_status("player not found");
        return -1;
    }
    snprintf(location, sizeof location, "location=%s", url);
    /* AAC from the camera, in this same pipeline. A second player opens the
     * DSP on its own and clears the picture to green. The two caps filters
     * are required: without them rtpmp4gdepay does not link to TIAuddec1. */
    with_audio = play_audio ? 1 : 0;
    set_audio_note(with_audio ? "on" : "off");
    /* The address drawn on fb0 stays up for the first 60 seconds.
     * Around that bar the picture on fb1 shows through. */
    if (overlay_left <= 0)
        fb_blank(1);
    pid = fork();
    if (pid < 0) {
        if (overlay_left <= 0)
            fb_blank(0);
        set_status("start failed");
        return -1;
    }
    if (pid == 0) {
        if (chdir(work_dir) != 0)
            _exit(126);
        if (setsid() < 0)
            _exit(126);
        logfd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (logfd >= 0) {
            dup2(logfd, 1);
            dup2(logfd, 2);
            if (logfd > 2)
                close(logfd);
        }
        argn = 0;
        argv[argn++] = gst_path;
        argv[argn++] = "rtspsrc";
        if (with_audio)
            argv[argn++] = "name=src";
        argv[argn++] = location;
        argv[argn++] = "protocols=4";
        argv[argn++] = "latency=200";
        argv[argn++] = "!";
        argv[argn++] = "application/x-rtp,media=video";
        argv[argn++] = "!";
        argv[argn++] = "rtph264depay";
        argv[argn++] = "!";
        argv[argn++] = "TIViddec2";
        argv[argn++] = "!";
        argv[argn++] = "TIDmaiVideoSink";
        argv[argn++] = "displayStd=FBDev";
        argv[argn++] = "displayDevice=/dev/fb1";
        argv[argn++] = "accelFrameCopy=false";
        argv[argn++] = "sync=false";
        /* Scale onto the framebuffer already in use. Do not set videoStd:
         * 720P_50 is not a mode this decoder can show, and it clears the
         * picture to green. A second player does the same, so sound is a
         * branch of this pipeline and never its own player. */
        if (fill_screen)
            argv[argn++] = "resizer=true";
        if (with_audio) {
            argv[argn++] = "src.";
            argv[argn++] = "!";
            argv[argn++] = "application/x-rtp,media=audio,encoding-name=MPEG4-GENERIC";
            argv[argn++] = "!";
            argv[argn++] = "rtpmp4gdepay";
            argv[argn++] = "!";
            argv[argn++] = "audio/mpeg,mpegversion=4";
            argv[argn++] = "!";
            argv[argn++] = "TIAuddec1";
            argv[argn++] = "!";
            argv[argn++] = "queue2";
            argv[argn++] = "max-size-buffers=8";
            argv[argn++] = "max-size-bytes=0";
            argv[argn++] = "max-size-time=0";
            argv[argn++] = "!";
            argv[argn++] = "syncsersink";
            argv[argn++] = "device=/dev/syncser0";
            argv[argn++] = "sync=false";
            argv[argn++] = "ignorediscont=true";
        }
        argv[argn] = NULL;
        envp[0] = "GST_REGISTRY=/etc/gstreamer/registry.bin";
        envp[1] = "PATH=/bin:/sbin:/usr/bin:/usr/sbin";
        envp[2] = "HOME=/tmp";
        envp[3] = NULL;
        execve(gst_path, argv, envp);
        _exit(127);
    }
    player_pid = pid;
    if (overlay_left <= 0)
        reblank_in = 3;
    display_used = 1;
    set_status("playing");
    return 0;
}

static void boot_cancel(void)
{
    boot_tries = 0;
    boot_wait = 0;
}

static void boot_tick(void)
{
    if (ip_wait > 0) {
        ip_wait--;
    } else if (overlay_left > 0) {
        show_ip();
        overlay_left--;
        if (overlay_left == 0) {
            fb_blank(1);
            reblank_in = 3;
        }
    } else if (reblank_in > 0 && player_alive()) {
        reblank_in--;
        if (reblank_in == 0)
            fb_blank(1);
    }
    if (boot_tries <= 0)
        return;
    if (player_alive()) {
        boot_alive++;
        if (boot_alive >= 8)
            boot_tries = 0;
        return;
    }
    boot_alive = 0;
    if (boot_wait > 0)
        boot_wait--;
    if (boot_wait == 0) {
        boot_tries--;
        start_player();
        boot_wait = 10;
    }
}

static void stop_player(void)
{
    int i;
    int status;

    overlay_left = 0;
    if (!player_alive()) {
        if (fb_hidden)
            fb_blank(0);
        set_status("stopped");
        return;
    }
    kill((pid_t)player_pid, SIGTERM);
    for (i = 0; i < 20; i++) {
        if (waitpid((pid_t)player_pid, &status, WNOHANG) == (pid_t)player_pid) {
            player_pid = 0;
            break;
        }
        usleep(100000);
    }
    if (player_pid > 0) {
        kill((pid_t)player_pid, SIGKILL);
        if (waitpid((pid_t)player_pid, &status, WNOHANG) == (pid_t)player_pid)
            player_pid = 0;
    }
    if (player_pid > 0) {
        set_status("stop requested, player not responding");
        return;
    }
    if (fb_hidden)
        fb_blank(0);
    set_status("stopped");
}

/* 1 means the new camera fills the screen, but another start would freeze. */
static int select_cam(int index)
{
    int was;
    int same;

    if (index < 0 || index >= cam_count)
        return 0;
    same = index == selected;
    was = player_alive();
    selected = index;
    sync_active();
    save_config();
    if (!was || same)
        return 0;
    if (fill_screen && display_used) {
        set_status("reboot to fill the screen");
        return 1;
    }
    stop_player();
    if (!player_alive())
        start_player();
    return 0;
}

static void page_open(struct outbuf *b, const char *title)
{
    b->p = page_buf;
    b->n = sizeof page_buf;
    b->used = 0;
    bappend(b,
        "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>CUSTOM 7701 STREAMER</title><style>"
        "body{margin:0;background:#f3f4f6;color:#1c1c1c;font:16px/1.45 sans-serif;}"
        "header{background:#161616;color:#fff;padding:18px 24px;display:flex;align-items:center;gap:16px;}"
        "header h1{font-size:16px;margin:0;font-weight:650;letter-spacing:.06em;}"
        "header p{margin:3px 0 0;color:#f5c400;font-size:12px;letter-spacing:.08em;text-transform:uppercase;}"
        "main{max-width:760px;margin:0 auto;padding:22px;}"
        ".card{background:#fff;border:1px solid #e2e2e2;border-radius:10px;padding:18px 20px;margin:0 0 18px;}"
        "h2{margin:0 0 14px;font-size:16px;}"
        "label{display:block;margin:12px 0 6px;font-size:14px;}"
        "label.choice{display:flex;align-items:flex-start;gap:10px;margin:16px 0;}"
        "input[type=text],input[type=password]{width:100%%;box-sizing:border-box;padding:8px 10px;border:1px solid #ccc;border-radius:6px;font:16px sans-serif;}"
        "button,.btn{font:15px sans-serif;border:0;border-radius:6px;padding:10px 16px;background:#e10600;color:#fff;cursor:pointer;}"
        "button.ghost{background:#444;}"
        "a{color:#9d1208;}"
        "a.btn{display:inline-block;margin-top:18px;text-decoration:none;}"
        ".actions{display:flex;flex-wrap:wrap;gap:16px;align-items:center;margin:18px 0 4px;}"
        ".actions form{margin:0;}"
        ".row{display:flex;gap:12px;align-items:center;padding:12px 0;border-top:1px solid #eee;}"
        ".row .meta{color:#555;font-size:13px;word-break:break-all;}"
        ".on{background:#fff6f5;margin:0 -8px;padding:12px 8px;border-radius:8px;}"
        ".status{display:inline-block;background:#161616;color:#fff;border-radius:99px;padding:2px 10px;font-size:13px;}"
        "details{margin:0 0 16px;}"
        "summary{cursor:pointer;display:inline-block;background:#fff;border:1px solid #ccc;border-radius:6px;padding:8px 14px;}"
        ".help{background:#fff;border:1px solid #e2e2e2;border-radius:10px;padding:12px 16px;margin-top:10px;}"
        ".note{color:#555;font-size:14px;}"
        ".modal{position:fixed;inset:0;background:rgba(0,0,0,.5);display:flex;align-items:center;justify-content:center;padding:22px;}"
        ".dialog{background:#fff;color:#1c1c1c;border-radius:12px;max-width:460px;width:100%%;padding:22px;box-shadow:0 16px 40px rgba(0,0,0,.28);}"
        "</style></head><body>");
    bappend(b,
        "<header><svg xmlns=\"http://www.w3.org/2000/svg\" width=\"48\" height=\"48\" viewBox=\"0 0 64 64\" aria-hidden=\"true\">"
        "<circle cx=\"32\" cy=\"32\" r=\"31\" fill=\"#f5c400\"/>"
        "<circle cx=\"32\" cy=\"32\" r=\"27.5\" fill=\"#d30800\"/>"
        "<rect x=\"21\" y=\"16\" width=\"22\" height=\"20\" rx=\"5\" fill=\"#161616\"/>"
        "<ellipse cx=\"32\" cy=\"36\" rx=\"22\" ry=\"7\" fill=\"#161616\"/>"
        "<rect x=\"21\" y=\"30\" width=\"22\" height=\"3.5\" rx=\"1\" fill=\"#f5c400\"/>"
        "</svg><div><h1>CUSTOM 7701 STREAMER</h1><p>%s</p></div></header><main>",
        title);
}

static void page_close(struct outbuf *b)
{
    bappend(b, "</main></body></html>");
}

static void render_setup(const char *msg)
{
    struct outbuf b;

    page_open(&b, "Set a password");
    bappend(&b, "<section class=\"card\"><h2>Set a password</h2><p class=\"note\">%s</p>"
        "<form method=\"post\" action=\"/setup\">"
        "<label>Password</label><input name=\"p1\" type=\"password\" autocomplete=\"new-password\">"
        "<label>Repeat password</label><input name=\"p2\" type=\"password\" autocomplete=\"new-password\">"
        "<p><button type=\"submit\">Save password</button></p></form></section>",
        msg);
    page_close(&b);
}

static void render_login(const char *msg)
{
    struct outbuf b;

    page_open(&b, "Sign in");
    bappend(&b, "<section class=\"card\"><h2>Sign in</h2><p class=\"note\">%s</p>"
        "<form method=\"post\" action=\"/login\">"
        "<label>Password</label><input name=\"password\" type=\"password\" autocomplete=\"current-password\">"
        "<p><button type=\"submit\">Sign in</button></p></form></section>",
        msg);
    page_close(&b);
}

static void render_reboot(void)
{
    struct outbuf b;

    page_open(&b, "Reboot");
    bappend(&b, "<section class=\"card\"><h2>Reboot the decoder?</h2>"
        "<p class=\"note\">The page comes back after the restart. If the picture is stuck, use the power switch.</p>"
        "<div class=\"actions\"><form method=\"post\" action=\"/reboot\"><button type=\"submit\">Reboot now</button></form>"
        "<form method=\"get\" action=\"/\"><button class=\"ghost\" type=\"submit\">Cancel</button></form></div>"
        "</section>");
    page_close(&b);
}

static void render_help_block(struct outbuf *b)
{
    bappend(b,
        "<details><summary>Help</summary><div class=\"help\">"
        "<p>This decoder plays one H.264 stream at a time.</p>"
        "<p>The stream must be Baseline, without CABAC. Main and High profiles use CABAC and do not play. "
        "Use the camera's low-resolution fluent stream, around 640 by 480. The high-resolution clear stream cannot be decoded.</p>"
        "<p>An address looks like rtsp://camera.example/stream. A camera login in that address is not shown again after you save.</p>"
        "<p>Each camera has its own fullscreen choice. Fullscreen stretches the picture onto the 720p output "
        "already set in the Axis display page. The first start after a reboot can do that. "
        "Starting the same stream again leaves a still picture, so the page asks for a reboot.</p>"
        "<p>For 60 seconds after a restart this page draws the decoder address on the picture. "
        "Then it is removed.</p>"
        "<p>The picture is on the DVI output. Play sound sends AAC from the camera to the 3.5 mm socket. "
        "Leave it off for a silent picture.</p>"
        "<p>The round button chooses the camera that plays. Click a name to change that camera. "
        "From another computer: curl -d \"id=1\" -d \"password=...\" http://this-decoder:8080/switch</p>"
        "</div></details>");
}

static void render_notice(struct outbuf *b, int notice)
{
    if (notice == 2) {
        bappend(b,
            "<div class=\"modal\"><div class=\"dialog\"><h2>Reboot to change the sound</h2>"
            "<p>The sound choice is saved. Starting the picture again in this same boot leaves it still or green. "
            "A reboot starts the picture and the sound together.</p>"
            "<p class=\"note\">Until the reboot the current picture stays as it is. "
            "If it is already green, the power switch clears it when a reboot from this page does not.</p>"
            "<div class=\"actions\"><form method=\"post\" action=\"/reboot\"><button type=\"submit\">Reboot now</button></form>"
            "<form method=\"get\" action=\"/\"><button class=\"ghost\" type=\"submit\">Not now</button></form></div>"
            "</div></div>");
        return;
    }
    bappend(b,
        "<div class=\"modal\"><div class=\"dialog\"><h2>Reboot to fill the screen</h2>"
        "<p>Fullscreen is saved. On this decoder the picture stays still if that stream is started again. "
        "A reboot makes it move and fill the screen.</p>"
        "<p class=\"note\">The picture that is playing now keeps going until the reboot. "
        "Leave fullscreen off on the camera if you want a moving picture with the black border, without rebooting.</p>"
        "<div class=\"actions\"><form method=\"post\" action=\"/reboot\"><button type=\"submit\">Reboot now</button></form>"
        "<form method=\"get\" action=\"/\"><button class=\"ghost\" type=\"submit\">Not now</button></form></div>"
        "</div></div>");
}

static void render_main(int edit, int notice)
{
    struct outbuf b;
    int i;
    char safe_name[NAME_MAX * 6];
    char safe_url[URL_MAX * 2];
    char shown[URL_MAX];

    player_alive();
    page_open(&b, "Playback");
    render_help_block(&b);
    bappend(&b, "<section class=\"card\"><h2>Playback</h2><p>Status <span class=\"status\">%s</span>. Sound: %s</p>",
        status_msg, audio_note);
    if (cam_count > 0 && url_set)
        bappend(&b, "<p>Selected: %d. Fullscreen: %s</p>",
            selected + 1, cams[selected].fill ? "on" : "off");
    bappend(&b, "<div class=\"actions\"><form method=\"post\" action=\"/start\"><button type=\"submit\">Start</button></form>"
        "<form method=\"post\" action=\"/stop\"><button class=\"ghost\" type=\"submit\">Stop</button></form></div>"
        "<form method=\"post\" action=\"/options\">"
        "<label class=\"choice\"><input name=\"autostart\" type=\"checkbox\" value=\"1\"%s> "
        "Start the selected stream when the decoder turns on</label>"
        "<label class=\"choice\"><input name=\"audio\" type=\"checkbox\" value=\"1\"%s> "
        "Play sound from the 3.5 mm output</label>"
        "<p class=\"note\">AAC from the camera plays on the 3.5 mm socket. Leave this off for picture only.</p>"
        "<div class=\"actions\"><button type=\"submit\">Save playback</button></div></form></section>",
        autostart ? " checked" : "", play_audio ? " checked" : "");

    bappend(&b, "<section class=\"card\"><h2>Cameras</h2>");
    if (cam_count == 0)
        bappend(&b, "<p class=\"note\">No cameras yet.</p>");
    for (i = 0; i < cam_count; i++) {
        redact_url(cams[i].url, shown, sizeof shown);
        html_escape(cams[i].name, safe_name, sizeof safe_name, 0);
        html_escape(shown, safe_url, sizeof safe_url, 0);
        bappend(&b, "<div class=\"row%s\">", i == selected ? " on" : "");
        bappend(&b, "<form method=\"post\" action=\"/select\"><input type=\"hidden\" name=\"id\" value=\"%d\">"
            "<input type=\"radio\" name=\"pick\"%s onchange=\"this.form.submit()\"></form>",
            i + 1, i == selected ? " checked" : "");
        bappend(&b, "<div><a href=\"/?edit=%d\">%s</a><div class=\"meta\">%s</div></div></div>",
            i + 1, safe_name, safe_url);
    }
    bappend(&b, "<p><a class=\"btn\" href=\"/?edit=0\">Add camera</a></p>");

    if (edit == 0 || (edit >= 1 && edit <= cam_count)) {
        const char *ename = "";
        if (edit >= 1)
            ename = cams[edit - 1].name;
        html_escape(ename, safe_name, sizeof safe_name, 1);
        bappend(&b, "<h2>%s</h2>", edit == 0 ? "New camera" : "Edit camera");
        if (edit >= 1) {
            redact_url(cams[edit - 1].url, shown, sizeof shown);
            html_escape(shown, safe_url, sizeof safe_url, 0);
            bappend(&b, "<p class=\"note\">Saved address: %s. Leave the field blank to keep it.</p>",
                safe_url);
        }
        bappend(&b, "<form id=\"cam\" method=\"post\" action=\"/save\">"
            "<input type=\"hidden\" name=\"edit\" value=\"%d\">"
            "<label>Name</label><input name=\"name\" type=\"text\" maxlength=\"63\" value=\"%s\">"
            "<label>Address</label><input name=\"url\" type=\"text\" autocomplete=\"off\">"
            "<label class=\"choice\"><input name=\"fill\" type=\"checkbox\" value=\"1\"%s> "
            "Fill the screen when this camera starts</label>"
            "<p class=\"note\">If this stream has already played since the last reboot, "
            "a fullscreen picture keeps moving only after a reboot.</p></form>",
            edit, safe_name, (edit >= 1 && cams[edit - 1].fill) ? " checked" : "");
        bappend(&b, "<div class=\"actions\"><button type=\"submit\" form=\"cam\">Save camera</button>");
        if (edit >= 1)
            bappend(&b, "<form method=\"post\" action=\"/delete\"><input type=\"hidden\" name=\"id\" value=\"%d\">"
                "<button class=\"ghost\" type=\"submit\">Delete</button></form>", edit);
        bappend(&b, "</div>");
    }
    bappend(&b, "</section>");
    bappend(&b, "<section class=\"card\"><h2>System</h2><div class=\"actions\">"
        "<form method=\"get\" action=\"/reboot\"><button class=\"ghost\" type=\"submit\">Reboot</button></form>"
        "<form method=\"post\" action=\"/logout\"><button class=\"ghost\" type=\"submit\">Sign out</button></form>"
        "</div></section>");
    if (notice)
        render_notice(&b, notice);
    page_close(&b);
}

static void send_all(int fd, const char *head, const char *body)
{
    write_full(fd, head, (int)strlen(head));
    if (body)
        write_full(fd, body, (int)strlen(body));
}

static void send_html(int fd)
{
    char head[200];

    snprintf(head, sizeof head,
        "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n",
        (int)strlen(page_buf));
    send_all(fd, head, page_buf);
}

static void send_html_cookie(int fd, const char *tok)
{
    char head[400];

    snprintf(head, sizeof head,
        "HTTP/1.0 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
        "Set-Cookie: p7701=%s; HttpOnly; Path=/\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n",
        tok, (int)strlen(page_buf));
    send_all(fd, head, page_buf);
}

static void send_redirect(int fd)
{
    const char *msg =
        "HTTP/1.0 303 See Other\r\nLocation: /\r\nContent-Length: 0\r\n"
        "Connection: close\r\n\r\n";
    send_all(fd, msg, NULL);
}

static void send_redirect_notice(int fd, int notice)
{
    char msg[160];

    snprintf(msg, sizeof msg,
        "HTTP/1.0 303 See Other\r\nLocation: /?notice=%d\r\nContent-Length: 0\r\n"
        "Connection: close\r\n\r\n",
        notice);
    send_all(fd, msg, NULL);
}

static void send_text(int fd, const char *text)
{
    char head[160];

    snprintf(head, sizeof head,
        "HTTP/1.0 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n",
        (int)strlen(text));
    send_all(fd, head, text);
}

static const char *header_end(const char *req)
{
    const char *e = strstr(req, "\r\n\r\n");
    return e ? e : req + strlen(req);
}

static int cookie_ok(const char *req)
{
    const char *end = header_end(req);
    const char *p = strstr(req, "p7701=");
    char tok[40];
    int n = 0;

    if (!session_tok[0] || !p || p >= end)
        return 0;
    p += 6;
    while (p < end && *p && *p != ';' && *p != ' ' && *p != '\r' && *p != '\n' && n < 32) {
        tok[n++] = *p++;
    }
    tok[n] = 0;
    if (n != 32 || !same_mem(tok, session_tok))
        return 0;
    if (p < end && *p && *p != ';' && *p != ' ' && *p != '\r' && *p != '\n')
        return 0;
    return 1;
}

static int issue_session(void)
{
    unsigned char raw[16];

    if (random_bytes(raw, 16) != 0)
        return -1;
    to_hex(raw, 16, session_tok);
    return 0;
}

static int set_new_password(const char *p1, const char *p2)
{
    unsigned char salt[16];

    if (!pass_allowed(p1) || !same_mem(p1, p2))
        return -1;
    if (random_bytes(salt, 16) != 0)
        return -1;
    to_hex(salt, 16, pass_salt);
    hash_password(pass_salt, p1, pass_hash);
    pass_set = 1;
    return save_config();
}

static int read_request(int fd, char *buf, int cap)
{
    int got = 0;
    int body_at = -1;
    int content_len = 0;

    while (got < cap - 1) {
        int r = read(fd, buf + got, (size_t)(cap - 1 - got));
        int i;
        if (r == 0)
            break;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        got += r;
        buf[got] = 0;
        if (body_at < 0) {
            for (i = 0; i + 3 < got; i++) {
                if (buf[i] == '\r' && buf[i + 1] == '\n' &&
                    buf[i + 2] == '\r' && buf[i + 3] == '\n') {
                    body_at = i + 4;
                    break;
                }
            }
            if (body_at >= 0) {
                char *cl = strstr(buf, "Content-Length:");
                if (!cl || cl > buf + body_at)
                    cl = strstr(buf, "Content-length:");
                if (cl && cl < buf + body_at)
                    content_len = atoi(cl + 15);
                if (content_len < 0 || content_len > BODY_MAX)
                    return -1;
            }
        }
        if (body_at >= 0 && got >= body_at + content_len)
            break;
    }
    buf[got] = 0;
    return got;
}

static void do_reboot(int fd)
{
    const char *msg =
        "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 11\r\n"
        "Connection: close\r\n\r\nrebooting\n";
    send_all(fd, msg, NULL);
    sync();
    reboot(RB_AUTOBOOT);
}

static void handle_client(int fd)
{
    char buf[BODY_MAX];
    char method[8];
    char path[96];
    char *query = NULL;
    char *body;
    struct form f;
    int n;
    int edit = -1;
    int notice = 0;
    int was_audio = 0;

    n = read_request(fd, buf, sizeof buf);
    if (n <= 0)
        return;
    if (sscanf(buf, "%7s %95s", method, path) != 2)
        return;
    query = strchr(path, '?');
    if (query) {
        *query++ = 0;
        if (strncmp(query, "edit=", 5) == 0)
            edit = atoi(query + 5);
        if (strstr(query, "notice=1"))
            notice = 1;
        else if (strstr(query, "notice=2"))
            notice = 2;
    }
    body = strstr(buf, "\r\n\r\n");
    body = body ? body + 4 : buf + n;
    memset(&f, 0, sizeof f);
    if (strcmp(method, "POST") == 0)
        form_read(body, &f);

    if (!pass_set) {
        if (strcmp(method, "POST") == 0 && strcmp(path, "/setup") == 0) {
            if (set_new_password(f.p1, f.p2) != 0)
                render_setup("Use 8 or more characters, and type the same password twice.");
            else
                render_login("Password saved. Sign in.");
        } else {
            render_setup("Choose a password for this page. At least 8 characters.");
        }
        send_html(fd);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/login") == 0) {
        if (!password_ok(f.password) || issue_session() != 0) {
            render_login("Wrong password.");
            send_html(fd);
        } else {
            render_main(-1, 0);
            send_html_cookie(fd, session_tok);
        }
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/switch") == 0) {
        if (!cookie_ok(buf) && !password_ok(f.password)) {
            send_text(fd, "denied\n");
            return;
        }
        if (!f.saw_id || f.id < 1 || f.id > cam_count) {
            send_text(fd, "no camera\n");
            return;
        }
        if (select_cam(f.id - 1))
            send_text(fd, "reboot\n");
        else
            send_text(fd, "ok\n");
        return;
    }

    if (!cookie_ok(buf)) {
        render_login("Sign in to continue.");
        send_html(fd);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(path, "/logout") == 0) {
        session_tok[0] = 0;
        send_redirect(fd);
        return;
    }
    if (strcmp(method, "GET") == 0 && strcmp(path, "/reboot") == 0) {
        render_reboot();
        send_html(fd);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/reboot") == 0) {
        do_reboot(fd);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/options") == 0) {
        was_audio = play_audio;
        autostart = f.saw_boot ? 1 : 0;
        play_audio = f.saw_audio ? 1 : 0;
        save_config();
        if (play_audio != was_audio && player_alive() && fill_screen && display_used) {
            set_status("reboot to change the sound");
            set_audio_note(play_audio ? "on after reboot" : "off after reboot");
            send_redirect_notice(fd, 2);
            return;
        }
        if (play_audio != was_audio && player_alive()) {
            stop_player();
            if (!player_alive())
                start_player();
        } else if (!player_alive()) {
            set_audio_note(play_audio ? "on" : "off");
        }
        if (player_alive())
            set_status("playing");
        else
            set_status("saved");
        fprintf(stderr, "saved\n");
        send_redirect(fd);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/save") == 0) {
        int idx = -1;
        int was_fill = 0;
        int want_fill = f.saw_fill ? 1 : 0;
        if (!f.saw_edit || !name_allowed(f.name)) {
            set_status("invalid settings");
            send_redirect(fd);
            return;
        }
        if (f.edit == 0) {
            if (!url_allowed(f.url) || cam_count >= CAM_MAX) {
                set_status("invalid settings");
                send_redirect(fd);
                return;
            }
            add_cam(f.name, f.url, want_fill, 1);
            if (cam_count == 1)
                selected = 0;
            idx = cam_count - 1;
        } else if (f.edit >= 1 && f.edit <= cam_count) {
            idx = f.edit - 1;
            if (f.saw_url && f.url[0] && !url_allowed(f.url)) {
                set_status("invalid settings");
                send_redirect(fd);
                return;
            }
            was_fill = cams[idx].fill;
            snprintf(cams[idx].name, NAME_MAX, "%s", f.name);
            cams[idx].fill = want_fill;
            cams[idx].fill_set = 1;
            if (f.saw_url && f.url[0])
                snprintf(cams[idx].url, URL_MAX, "%s", f.url);
        } else {
            set_status("invalid settings");
            send_redirect(fd);
            return;
        }
        sync_active();
        save_config();
        set_status("saved");
        fprintf(stderr, "saved\n");
        if (idx == selected && want_fill && !was_fill && display_used) {
            set_status("reboot to fill the screen");
            send_redirect_notice(fd, 1);
            return;
        }
        send_redirect(fd);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/delete") == 0) {
        int idx;
        int j;
        if (!f.saw_id || f.id < 1 || f.id > cam_count) {
            send_redirect(fd);
            return;
        }
        idx = f.id - 1;
        if (idx == selected && player_alive())
            stop_player();
        for (j = idx; j < cam_count - 1; j++)
            cams[j] = cams[j + 1];
        cam_count--;
        if (selected >= cam_count)
            selected = cam_count > 0 ? cam_count - 1 : 0;
        sync_active();
        save_config();
        set_status("saved");
        send_redirect(fd);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/select") == 0) {
        if (f.saw_id && select_cam(f.id - 1))
            send_redirect_notice(fd, 1);
        else
            send_redirect(fd);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/start") == 0) {
        boot_cancel();
        sync_active();
        if (!player_alive() && fill_screen && display_used) {
            set_status("reboot to fill the screen");
            fprintf(stderr, "start: reboot for fullscreen\n");
            send_redirect_notice(fd, 1);
            return;
        }
        start_player();
        fprintf(stderr, "start: %s\n", status_msg);
        send_redirect(fd);
        return;
    }
    if (strcmp(method, "POST") == 0 && strcmp(path, "/stop") == 0) {
        boot_cancel();
        stop_player();
        fprintf(stderr, "stop: %s\n", status_msg);
        send_redirect(fd);
        return;
    }
    if (strcmp(method, "GET") == 0 && strcmp(path, "/") == 0) {
        render_main(edit, notice);
        send_html(fd);
        return;
    }
    send_redirect(fd);
}

static void on_term(int sig)
{
    int blankfd;

    (void)sig;
    if (player_pid > 0)
        kill((pid_t)player_pid, SIGTERM);
    blankfd = open("/sys/class/graphics/fb0/blank", O_WRONLY);
    if (blankfd >= 0) {
        write(blankfd, "0\n", 2);
        close(blankfd);
    }
    _exit(0);
}

static void detach_background(void)
{
    pid_t pid;
    int logfd;

    pid = fork();
    if (pid < 0)
        _exit(1);
    if (pid > 0)
        _exit(0);
    if (setsid() < 0)
        _exit(1);
    pid = fork();
    if (pid < 0)
        _exit(1);
    if (pid > 0)
        _exit(0);
    logfd = open("/dev/null", O_RDWR);
    if (logfd >= 0) {
        dup2(logfd, 0);
        dup2(logfd, 1);
        dup2(logfd, 2);
        if (logfd > 2)
            close(logfd);
    }
    logfd = open("/tmp/playerd.log", O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (logfd >= 0) {
        dup2(logfd, 1);
        dup2(logfd, 2);
        if (logfd > 2)
            close(logfd);
    }
}

static int usage(void)
{
    fprintf(stderr,
        "usage: playerd [-b] [-p port] [-c file] [-g gst] [-d dir] [-l log]\n");
    return 2;
}

int main(int argc, char **argv)
{
    int i;
    int srv;
    struct sockaddr_in addr;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-p") == 0 && i + 1 < argc)
            listen_port = atoi(argv[++i]);
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc)
            snprintf(config_path, sizeof config_path, "%s", argv[++i]);
        else if (strcmp(argv[i], "-g") == 0 && i + 1 < argc)
            snprintf(gst_bin, sizeof gst_bin, "%s", argv[++i]);
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc)
            snprintf(work_dir, sizeof work_dir, "%s", argv[++i]);
        else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc)
            snprintf(log_path, sizeof log_path, "%s", argv[++i]);
        else if (strcmp(argv[i], "-b") == 0)
            background = 1;
        else
            return usage();
    }
    if (listen_port < 1 || listen_port > 65535)
        return usage();
    if (background)
        detach_background();
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGINT, on_term);
    signal(SIGTERM, on_term);
    load_config();

    srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0)
        return 1;
    i = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &i, sizeof i);
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)listen_port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) != 0) {
        fprintf(stderr, "port %d busy\n", listen_port);
        return 1;
    }
    if (listen(srv, 4) != 0)
        return 1;
    fprintf(stderr, "p7701-player listening on port %d\n", listen_port);
    if (background) {
        overlay_left = 60;
        ip_wait = 8;
    }
    if (autostart && url_set) {
        /* One start, after the display is ready. A second start in the
         * same boot leaves the picture green until the next reboot. */
        boot_wait = 45;
        boot_tries = 1;
        set_status("starting soon");
    }

    for (;;) {
        fd_set fds;
        struct timeval tv;
        int ready;
        int client;

        player_alive();
        FD_ZERO(&fds);
        FD_SET(srv, &fds);
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        ready = select(srv + 1, &fds, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (ready == 0) {
            boot_tick();
            continue;
        }
        client = accept(srv, NULL, NULL);
        if (client < 0)
            continue;
        handle_client(client);
        close(client);
    }
}
