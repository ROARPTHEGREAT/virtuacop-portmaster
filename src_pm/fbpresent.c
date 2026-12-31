/*
 * fbpresent.c - Fast ARM64 X11-to-fbdev presenter for headless Westonpack
 *
 * Captures the largest mapped window from headless Xwayland via libX11
 * (dlopen'd at runtime) and presents it to /dev/fb0 with true double-buffered
 * FBIOPAN_DISPLAY page flipping (dismissing Stock OS loading overlays on
 * Allwinner H700 disp2 and eliminating tearing).
 *
 * Usage: fbpresent [target_fps] [fit|stretch|1:1] [screenshot.bmp]
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef unsigned long XID;
typedef XID Window;
typedef XID Drawable;
typedef struct _XDisplay Display;
typedef int (*XErrorHandler)(Display *, void *);

typedef struct {
    int x, y;
    int width, height;
    int border_width;
    int depth;
    void *visual;
    Window root;
    int c_class;
    int bit_gravity;
    int win_gravity;
    int backing_store;
    unsigned long backing_planes;
    unsigned long backing_pixel;
    int save_under;
    unsigned long colormap;
    int map_installed;
    int map_state;
    long all_event_masks;
    long your_event_mask;
    long do_not_propagate_mask;
    int override_redirect;
    void *screen;
} XWindowAttributes;

typedef struct _XImage {
    int width, height;
    int xoffset;
    int format;
    char *data;
    int byte_order;
    int bitmap_unit;
    int bitmap_bit_order;
    int bitmap_pad;
    int depth;
    int bytes_per_line;
    int bits_per_pixel;
    unsigned long red_mask;
    unsigned long green_mask;
    unsigned long blue_mask;
    char *obdata;
    struct {
        struct _XImage *(*create_image)(void);
        int (*destroy_image)(struct _XImage *);
    } f;
} XImage;

#define IsViewable 2
#define InputOutput 1
#define ZPixmap 2

typedef Display *(*fn_XOpenDisplay)(const char *);
typedef int (*fn_XCloseDisplay)(Display *);
typedef Window (*fn_XDefaultRootWindow)(Display *);
typedef int (*fn_XQueryTree)(Display *, Window, Window *, Window *, Window **, unsigned int *);
typedef int (*fn_XGetWindowAttributes)(Display *, Window, XWindowAttributes *);
typedef int (*fn_XFree)(void *);
typedef XImage *(*fn_XGetImage)(Display *, Drawable, int, int, unsigned int, unsigned int, unsigned long, int);
typedef XErrorHandler (*fn_XSetErrorHandler)(XErrorHandler);

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int sig) { (void)sig; g_stop = 1; }
static int x_err_handler(Display *d, void *e) { (void)d; (void)e; return 0; }

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_sec(double s) {
    if (s <= 0.0) return;
    struct timespec ts;
    ts.tv_sec = (time_t)s;
    ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    if (ts.tv_nsec >= 1000000000L) ts.tv_nsec = 999999999L;
    nanosleep(&ts, NULL);
}

static inline uint32_t swap_rb(uint32_t p) {
    return (p & 0x0000FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16) | 0xFF000000u;
}

static void save_bmp(const char *path, const uint8_t *src, int stride, int w, int h, int swap_src_rb) {
    if (!path || !path[0]) return;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    uint32_t pix_bytes = (uint32_t)(w * h * 4);
    uint8_t hdr[54];
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B'; hdr[1] = 'M';
    uint32_t fsz = 54 + pix_bytes;
    uint32_t off = 54, bih = 40;
    int32_t bw = w, bh = -h;
    uint16_t planes = 1, bpp = 32;
    memcpy(hdr + 2, &fsz, 4);
    memcpy(hdr + 10, &off, 4);
    memcpy(hdr + 14, &bih, 4);
    memcpy(hdr + 18, &bw, 4);
    memcpy(hdr + 22, &bh, 4);
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &pix_bytes, 4);
    fwrite(hdr, 1, sizeof(hdr), f);
    uint32_t *rowbuf = (uint32_t *)malloc((size_t)w * 4);
    if (rowbuf) {
        for (int y = 0; y < h; y++) {
            const uint32_t *srow = (const uint32_t *)(src + (size_t)y * (size_t)stride);
            for (int x = 0; x < w; x++) {
                rowbuf[x] = swap_src_rb ? swap_rb(srow[x]) : (srow[x] | 0xFF000000u);
            }
            fwrite(rowbuf, 4, (size_t)w, f);
        }
        free(rowbuf);
    }
    fclose(f);
    rename(tmp, path);
}

static void clear_fb_pages(uint8_t *fb, uint32_t line, uint32_t xres, uint32_t yres, int num_pages) {
    for (int p = 0; p < num_pages; p++) {
        uint32_t ybase = (uint32_t)p * yres;
        for (uint32_t y = 0; y < yres; y++) {
            uint32_t *row = (uint32_t *)(fb + (size_t)(ybase + y) * line);
            for (uint32_t x = 0; x < xres; x++) row[x] = 0xFF000000u;
        }
    }
}

static int blit_image(
    uint8_t *fb, uint32_t line, uint32_t xres, uint32_t yres, uint32_t xoff, uint32_t yoff,
    int num_pages, const uint8_t *src, int src_stride, int sw, int sh, int mode, int do_swap_rb,
    int *prev_dw, int *prev_dh
) {
    int dw, dh;
    if (mode == 2) {
        dw = (int)xres;
        dh = (int)yres;
    } else if (mode == 1 && sw <= (int)xres && sh <= (int)yres) {
        dw = sw;
        dh = sh;
    } else {
        if (sw <= (int)xres && sh <= (int)yres && (sw == (int)xres || sh == (int)yres)) {
            dw = sw;
            dh = sh;
        } else {
            double sx = (double)xres / (double)sw;
            double sy = (double)yres / (double)sh;
            double s = sx < sy ? sx : sy;
            dw = (int)(sw * s + 0.5);
            dh = (int)(sh * s + 0.5);
            if (dw < 1) dw = 1;
            if (dh < 1) dh = 1;
            if (dw > (int)xres) dw = (int)xres;
            if (dh > (int)yres) dh = (int)yres;
        }
    }

    if (dw != *prev_dw || dh != *prev_dh) {
        clear_fb_pages(fb, line, xres, yres, num_pages);
        *prev_dw = dw;
        *prev_dh = dh;
        fprintf(stdout, "[fbpresent] blit %dx%d -> %dx%d centered on %ux%u (pages=%d swap_rb=%d)\n",
                sw, sh, dw, dh, xres, yres, num_pages, do_swap_rb);
        fflush(stdout);
    }

    int dx = ((int)xres - dw) / 2;
    int dy = ((int)yres - dh) / 2;
    int lit_samples = 0;

    if (dw == sw && dh == sh) {
        if (!do_swap_rb) {
            int pairs = dw / 2;
            int rem = dw & 1;
            for (int y = 0; y < dh; y++) {
                const uint32_t *srow = (const uint32_t *)(src + (size_t)y * (size_t)src_stride);
                uint32_t *drow = (uint32_t *)(fb + (size_t)(yoff + (uint32_t)(dy + y)) * line + (size_t)(xoff + (uint32_t)dx) * 4);
                const uint64_t *s64 = (const uint64_t *)srow;
                uint64_t *d64 = (uint64_t *)drow;
                for (int i = 0; i < pairs; i++) {
                    d64[i] = s64[i] | 0xFF000000FF000000ULL;
                }
                if (rem) drow[dw - 1] = srow[dw - 1] | 0xFF000000u;
                if ((y & 15) == 0) {
                    for (int x = 0; x < dw; x += 32) {
                        if ((srow[x] & 0x00FFFFFFu) != 0) lit_samples++;
                    }
                }
            }
        } else {
            for (int y = 0; y < dh; y++) {
                const uint32_t *srow = (const uint32_t *)(src + (size_t)y * (size_t)src_stride);
                uint32_t *drow = (uint32_t *)(fb + (size_t)(yoff + (uint32_t)(dy + y)) * line + (size_t)(xoff + (uint32_t)dx) * 4);
                for (int x = 0; x < dw; x++) drow[x] = swap_rb(srow[x]);
                if ((y & 15) == 0) {
                    for (int x = 0; x < dw; x += 32) {
                        if ((srow[x] & 0x00FFFFFFu) != 0) lit_samples++;
                    }
                }
            }
        }
    } else {
        uint32_t xmap[2048];
        if (dw > 2048) dw = 2048;
        for (int x = 0; x < dw; x++) {
            xmap[x] = (uint32_t)((int64_t)x * sw / dw);
        }
        for (int y = 0; y < dh; y++) {
            int sy = (int)((int64_t)y * sh / dh);
            const uint32_t *srow = (const uint32_t *)(src + (size_t)sy * (size_t)src_stride);
            uint32_t *drow = (uint32_t *)(fb + (size_t)(yoff + (uint32_t)(dy + y)) * line + (size_t)(xoff + (uint32_t)dx) * 4);
            if (!do_swap_rb) {
                for (int x = 0; x < dw; x++) drow[x] = srow[xmap[x]] | 0xFF000000u;
            } else {
                for (int x = 0; x < dw; x++) drow[x] = swap_rb(srow[xmap[x]]);
            }
            if ((y & 15) == 0) {
                for (int x = 0; x < dw; x += 32) {
                    if ((srow[xmap[x]] & 0x00FFFFFFu) != 0) lit_samples++;
                }
            }
        }
    }

    return lit_samples > 2;
}

static Window find_biggest_window(
    Display *dpy, Window root,
    fn_XQueryTree pQueryTree, fn_XGetWindowAttributes pGetAttr, fn_XFree pFree,
    XWindowAttributes *best_attr
) {
    Window r = 0, parent = 0, *kids = NULL;
    unsigned int nkids = 0;
    if (!pQueryTree(dpy, root, &r, &parent, &kids, &nkids)) return 0;

    Window best = 0;
    int64_t best_area = 0;
    for (unsigned int i = 0; i < nkids; i++) {
        XWindowAttributes a;
        if (pGetAttr(dpy, kids[i], &a) && a.map_state == IsViewable && a.c_class == InputOutput) {
            int64_t area = (int64_t)a.width * (int64_t)a.height;
            if (area > 64 * 64 && area >= best_area) {
                best = kids[i];
                best_area = area;
                *best_attr = a;
            }
        }
    }
    if (kids) pFree(kids);
    return best;
}

int main(int argc, char **argv) {
    double target_fps = (argc > 1) ? atof(argv[1]) : 60.0;
    if (target_fps < 5.0 || target_fps > 120.0) target_fps = 60.0;
    double frame_period = 1.0 / target_fps;

    int mode = 0;
    if (argc > 2) {
        if (strcmp(argv[2], "1:1") == 0) mode = 1;
        else if (strcmp(argv[2], "stretch") == 0) mode = 2;
    }
    const char *shot_path = (argc > 3 && argv[3][0]) ? argv[3] : NULL;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) {
        fprintf(stderr, "[fbpresent] open /dev/fb0 failed: %s\n", strerror(errno));
        return 1;
    }

    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo) < 0 || ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        fprintf(stderr, "[fbpresent] fb ioctl failed: %s\n", strerror(errno));
        close(fbfd);
        return 1;
    }

    int num_pages = 1;
    if (vinfo.yres_virtual >= vinfo.yres * 2 && finfo.smem_len >= finfo.line_length * vinfo.yres * 2) {
        num_pages = 2;
    }

    fprintf(stdout, "[fbpresent] fb0 %ux%u (virt %ux%u off %u,%u) bpp=%u rgb_off=%u,%u,%u smem=%u line=%u pages=%d target=%.0ffps\n",
            vinfo.xres, vinfo.yres, vinfo.xres_virtual, vinfo.yres_virtual,
            vinfo.xoffset, vinfo.yoffset, vinfo.bits_per_pixel,
            vinfo.red.offset, vinfo.green.offset, vinfo.blue.offset,
            finfo.smem_len, finfo.line_length, num_pages, target_fps);
    fflush(stdout);

    if (vinfo.bits_per_pixel != 32 || finfo.line_length < vinfo.xres * 4) {
        fprintf(stderr, "[fbpresent] unsupported framebuffer format\n");
        close(fbfd);
        return 1;
    }

    uint8_t *fb = (uint8_t *)mmap(NULL, finfo.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED) {
        fprintf(stderr, "[fbpresent] mmap failed: %s\n", strerror(errno));
        close(fbfd);
        return 1;
    }

    /* Take over display controller immediately & clear both pages to black */
    ioctl(fbfd, FBIOBLANK, FB_BLANK_UNBLANK);
    clear_fb_pages(fb, finfo.line_length, vinfo.xres, vinfo.yres, num_pages);
    vinfo.xoffset = 0;
    vinfo.yoffset = 0;
    int pan_rc = ioctl(fbfd, FBIOPAN_DISPLAY, &vinfo);
    fprintf(stdout, "[fbpresent] initial FBIOPAN_DISPLAY rc=%d errno=%d\n", pan_rc, pan_rc < 0 ? errno : 0);
    fflush(stdout);

    void *libx11 = dlopen("/tmp/weston/lib_aarch64/libX11.so.6", RTLD_LAZY);
    if (!libx11) libx11 = dlopen("libX11.so.6", RTLD_LAZY);
    if (!libx11) {
        fprintf(stderr, "[fbpresent] cannot load libX11.so.6: %s\n", dlerror());
        munmap(fb, finfo.smem_len);
        close(fbfd);
        return 1;
    }

    fn_XOpenDisplay pOpenDisplay = (fn_XOpenDisplay)dlsym(libx11, "XOpenDisplay");
    fn_XCloseDisplay pCloseDisplay = (fn_XCloseDisplay)dlsym(libx11, "XCloseDisplay");
    fn_XDefaultRootWindow pDefaultRoot = (fn_XDefaultRootWindow)dlsym(libx11, "XDefaultRootWindow");
    fn_XQueryTree pQueryTree = (fn_XQueryTree)dlsym(libx11, "XQueryTree");
    fn_XGetWindowAttributes pGetAttr = (fn_XGetWindowAttributes)dlsym(libx11, "XGetWindowAttributes");
    fn_XFree pFree = (fn_XFree)dlsym(libx11, "XFree");
    fn_XGetImage pGetImage = (fn_XGetImage)dlsym(libx11, "XGetImage");
    fn_XSetErrorHandler pSetErr = (fn_XSetErrorHandler)dlsym(libx11, "XSetErrorHandler");

    if (!pOpenDisplay || !pDefaultRoot || !pQueryTree || !pGetAttr || !pFree || !pGetImage || !pSetErr) {
        fprintf(stderr, "[fbpresent] missing X11 symbols\n");
        munmap(fb, finfo.smem_len);
        close(fbfd);
        return 1;
    }

    pSetErr(x_err_handler);

    Display *dpy = NULL;
    for (int i = 0; i < 150 && !g_stop; i++) {
        dpy = pOpenDisplay(NULL);
        if (dpy) break;
        sleep_sec(0.1);
    }
    if (!dpy) {
        fprintf(stderr, "[fbpresent] could not open X display\n");
        munmap(fb, finfo.smem_len);
        close(fbfd);
        return 1;
    }

    Window root = pDefaultRoot(dpy);
    XWindowAttributes ra;
    memset(&ra, 0, sizeof(ra));
    pGetAttr(dpy, root, &ra);
    fprintf(stdout, "[fbpresent] X11 root %dx%d\n", ra.width, ra.height);
    fflush(stdout);

    Window win = 0, last_win = 0;
    XWindowAttributes wa;
    memset(&wa, 0, sizeof(wa));
    int last_w = -1, last_h = -1;
    int prev_dw = -1, prev_dh = -1;
    int first_shown = 0;
    int masks_logged = 0;
    int cur_page = 0;
    int frames = 0, lit = 0;
    double recheck_at = 0.0;
    double report_at = now_sec() + 15.0;
    double shot_at = now_sec() + 20.0;

    while (!g_stop) {
        double t0 = now_sec();
        if (t0 >= recheck_at) {
            win = find_biggest_window(dpy, root, pQueryTree, pGetAttr, pFree, &wa);
            recheck_at = t0 + 0.5;
            if (win != last_win || wa.width != last_w || wa.height != last_h) {
                fprintf(stdout, "[fbpresent] window id=0x%lx pos=%d,%d size=%dx%d depth=%d\n",
                        win, wa.x, wa.y, wa.width, wa.height, wa.depth);
                fflush(stdout);
                last_win = win;
                last_w = wa.width;
                last_h = wa.height;
            }
        }

        int ok = 0;
        if (win) {
            int x0 = wa.x < 0 ? -wa.x : 0;
            int y0 = wa.y < 0 ? -wa.y : 0;
            int max_w = (wa.x + wa.width > ra.width) ? (ra.width - wa.x) : wa.width;
            int max_h = (wa.y + wa.height > ra.height) ? (ra.height - wa.y) : wa.height;
            int w = max_w - x0;
            int h = max_h - y0;
            if (w > 0 && h > 0) {
                XImage *img = pGetImage(dpy, win, x0, y0, (unsigned int)w, (unsigned int)h, 0xFFFFFFFFUL, ZPixmap);
                if (img) {
                    if (img->bits_per_pixel == 32 && img->data) {
                        int do_swap_rb = 0;
                        if (img->red_mask != 0 && img->blue_mask != 0) {
                            uint32_t fb_rmask = 0xFFu << vinfo.red.offset;
                            uint32_t fb_bmask = 0xFFu << vinfo.blue.offset;
                            if ((uint32_t)img->red_mask == fb_bmask && (uint32_t)img->blue_mask == fb_rmask) {
                                do_swap_rb = 1;
                            }
                        }
                        if (!masks_logged) {
                            masks_logged = 1;
                            fprintf(stdout, "[fbpresent] XImage masks R=0x%lx G=0x%lx B=0x%lx swap_rb=%d\n",
                                    img->red_mask, img->green_mask, img->blue_mask, do_swap_rb);
                            fflush(stdout);
                        }

                        int next_page = (num_pages == 2) ? (cur_page ^ 1) : 0;
                        uint32_t draw_yoff = (uint32_t)next_page * vinfo.yres;
                        int is_lit = blit_image(
                            fb, finfo.line_length, vinfo.xres, vinfo.yres, 0, draw_yoff,
                            num_pages, (const uint8_t *)img->data, img->bytes_per_line, w, h,
                            mode, do_swap_rb, &prev_dw, &prev_dh
                        );

                        vinfo.xoffset = 0;
                        vinfo.yoffset = draw_yoff;
                        double t_pan0 = now_sec();
                        if (ioctl(fbfd, FBIOPAN_DISPLAY, &vinfo) < 0 && num_pages == 2) {
                            num_pages = 1;
                            cur_page = 0;
                            vinfo.yoffset = 0;
                            ioctl(fbfd, FBIOPAN_DISPLAY, &vinfo);
                        } else {
                            cur_page = next_page;
                        }
                        double pan_elapsed = now_sec() - t_pan0;
                        /* If FBIOPAN_DISPLAY already blocked on hardware VSync (>= 8ms), skip extra sleep */
                        ok = (pan_elapsed >= 0.008) ? 2 : 1;

                        frames++;
                        if (is_lit) {
                            lit++;
                            if (!first_shown) {
                                first_shown = 1;
                                fprintf(stdout, "[fbpresent] first frame shown: yes (%dx%d)\n", w, h);
                                fflush(stdout);
                            }
                            if (shot_path && t0 >= shot_at) {
                                int bmp_swap = (img->red_mask == 0x000000FFUL);
                                save_bmp(shot_path, (const uint8_t *)img->data, img->bytes_per_line, w, h, bmp_swap);
                                shot_at = t0 + 30.0;
                            }
                        }
                    }
                    if (img->f.destroy_image) img->f.destroy_image(img);
                } else {
                    recheck_at = 0.0;
                }
            }
        }

        double t1 = now_sec();
        if (t1 >= report_at) {
            fprintf(stdout, "[fbpresent] %d frames in 15s (%.1f fps), %d non-black\n",
                    frames, (double)frames / 15.0, lit);
            fflush(stdout);
            frames = 0;
            lit = 0;
            report_at = t1 + 15.0;
        }

        if (ok == 1) {
            double rem = frame_period - (t1 - t0);
            if (rem > 0.001) sleep_sec(rem);
        } else if (ok == 0) {
            sleep_sec(0.05);
        }
    }

    vinfo.xoffset = 0;
    vinfo.yoffset = 0;
    ioctl(fbfd, FBIOPAN_DISPLAY, &vinfo);
    if (pCloseDisplay) pCloseDisplay(dpy);
    munmap(fb, finfo.smem_len);
    close(fbfd);
    return 0;
}
