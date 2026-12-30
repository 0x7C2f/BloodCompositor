#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <libdrm/drm.h>
#include <libdrm/drm_mode.h>
#include <libinput.h>
#include <libseat.h>
#include <libudev.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-protocol.h"

#define MAX_CLIENTS 64
#define EV_QUEUE_CAP 64

// Event types returned by bc_poll_event
#define BC_EV_NONE 0
#define BC_EV_CLIENT_ADD 1
#define BC_EV_CLIENT_REMOVE 2
#define BC_EV_DAMAGE 3
#define BC_EV_ACTION 4
#define BC_EV_QUIT 5

// Action IDs for BC_EV_ACTION
#define BC_ACT_SPAWN_TERM 1
#define BC_ACT_CLOSE 2
#define BC_ACT_FOCUS_NEXT 3
#define BC_ACT_FOCUS_PREV 4
#define BC_ACT_TOGGLE_LAYOUT 5
#define BC_ACT_TOGGLE_FLOAT 6
#define BC_ACT_WS_SWITCH 7
#define BC_ACT_WS_MOVE 8
#define BC_ACT_QUIT 9

typedef struct {
    int32_t kind;
    int32_t a;
    int32_t b;
} BcEvent;

typedef struct {
    int active;
    int id;
    struct wl_resource *surface;
    struct wl_resource *xdg_surface;
    struct wl_resource *xdg_toplevel;
    struct wl_resource *pending_buf;
    struct wl_resource *current_buf;
    struct wl_resource *frame_cbs[4];
    int drawn;
    struct wl_listener surface_destroy;
    int x, y, w, h;
} BcClient;

typedef struct {
    uint32_t fb_id;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
    uint32_t *pixels;
    int32_t width;
    int32_t height;
} DrmBuf;

typedef struct {
    struct wl_client *wlc;
    struct wl_resource *kb;
    struct wl_resource *ptr;
} BcDev;

typedef struct {
    struct libseat *seat;
    int seat_active;
    int flip_pending;
    int want_redraw;
    int modeset_needed;
    int drm_fd;
    int drm_dev_id;
    uint32_t conn_id;
    uint32_t crtc_id;
    drmModeModeInfo mode;
    drmModeCrtc *saved_crtc;
    DrmBuf bufs[2];
    int cur_buf;
    int active_buf;

    struct udev *udev;
    struct libinput *libinput;
    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;
    uint32_t mods_super;
    uint32_t mods_ctrl;
    uint32_t mods_alt;
    uint32_t mods_shift;

    struct wl_display *display;
    char socket_name[64];
    int keymap_fd;
    uint32_t keymap_size;
    int32_t cursor_x;
    int32_t cursor_y;
    int hovered_client_id;

    BcDev devs[MAX_CLIENTS];
    BcClient clients[MAX_CLIENTS];
    int next_client_id;
    int focused_client_id;

    BcEvent evq[EV_QUEUE_CAP];
    int ev_head;
    int ev_tail;
    int quit;
} BcState;

static BcState g;
static volatile sig_atomic_t g_sig_quit = 0;
static void page_flip_handler(int fd, unsigned int seq, unsigned int sec, unsigned int usec, void *data);

static void on_sig(int sig) {
    (void)sig;
    g_sig_quit = 1;
}

static void ev_push(int32_t kind, int32_t a, int32_t b) {
    int next = (g.ev_tail + 1) % EV_QUEUE_CAP;
    if (next == g.ev_head) return;
    g.evq[g.ev_tail].kind = kind;
    g.evq[g.ev_tail].a = a;
    g.evq[g.ev_tail].b = b;
    g.ev_tail = next;
}

static void seat_enable(struct libseat *seat, void *userdata) {
    (void)seat; (void)userdata;
    g.seat_active = 1;
    g.flip_pending = 0;
    g.modeset_needed = 1;
    if (g.libinput) libinput_resume(g.libinput);
    ev_push(BC_EV_DAMAGE, 0, 0);
}

static void seat_disable(struct libseat *seat, void *userdata) {
    (void)seat; (void)userdata;
    g.seat_active = 0;
    if (g.libinput) libinput_suspend(g.libinput);
    libseat_disable_seat(g.seat);
}

static const struct libseat_seat_listener g_seat_listener = {
    .enable_seat = seat_enable,
    .disable_seat = seat_disable,
};

static int li_open_restricted(const char *path, int flags, void *userdata) {
    (void)userdata; (void)flags;
    int fd = -1;
    if (libseat_open_device(g.seat, path, &fd) < 0) return -errno;
    return fd;
}

static void li_close_restricted(int fd, void *userdata) {
    (void)userdata;
    close(fd);
}

static const struct libinput_interface g_li_iface = {
    .open_restricted = li_open_restricted,
    .close_restricted = li_close_restricted,
};

static int drm_buf_create(DrmBuf *b, int32_t w, int32_t h) {
    struct drm_mode_create_dumb creq;
    memset(&creq, 0, sizeof(creq));
    creq.width = (uint32_t)w;
    creq.height = (uint32_t)h;
    creq.bpp = 32;
    if (drmIoctl(g.drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return -1;

    uint32_t fb_id = 0;
    if (drmModeAddFB(g.drm_fd, (uint32_t)w, (uint32_t)h, 24, 32, creq.pitch, creq.handle, &fb_id) != 0) {
        return -1;
    }

    struct drm_mode_map_dumb mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.handle = creq.handle;
    if (drmIoctl(g.drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) return -1;

    void *map = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, g.drm_fd, (off_t)mreq.offset);
    if (map == MAP_FAILED) return -1;

    b->fb_id = fb_id;
    b->handle = creq.handle;
    b->pitch = creq.pitch;
    b->size = creq.size;
    b->pixels = (uint32_t *)map;
    b->width = w;
    b->height = h;
    return 0;
}

static void drm_buf_destroy(DrmBuf *b) {
    if (b->pixels && b->pixels != MAP_FAILED) munmap(b->pixels, b->size);
    if (b->fb_id) drmModeRmFB(g.drm_fd, b->fb_id);
    if (b->handle) {
        struct drm_mode_destroy_dumb dreq;
        memset(&dreq, 0, sizeof(dreq));
        dreq.handle = b->handle;
        drmIoctl(g.drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    memset(b, 0, sizeof(*b));
}

static int setup_drm(void) {
    const char *card = "/dev/dri/card0";
    for (int i = 0; i < 4; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/dri/card%d", i);
        int fd = -1;
        int dev_id = libseat_open_device(g.seat, path, &fd);
        if (dev_id >= 0 && fd >= 0) {
            drmModeRes *res = drmModeGetResources(fd);
            if (res) {
                for (int c = 0; c < res->count_connectors; c++) {
                    drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[c]);
                    if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
                        g.drm_fd = fd;
                        g.drm_dev_id = dev_id;
                        g.conn_id = conn->connector_id;
                        g.mode = conn->modes[0];
                        drmModeEncoder *enc = conn->encoder_id ? drmModeGetEncoder(fd, conn->encoder_id) : NULL;
                        if (enc) {
                            g.crtc_id = enc->crtc_id;
                            drmModeFreeEncoder(enc);
                        } else if (res->count_crtcs > 0) {
                            g.crtc_id = res->crtcs[0];
                        }
                        drmModeFreeConnector(conn);
                        drmModeFreeResources(res);
                        card = path;
                        (void)card;
                        goto found;
                    }
                    if (conn) drmModeFreeConnector(conn);
                }
                drmModeFreeResources(res);
            }
            close(fd);
            libseat_close_device(g.seat, dev_id);
        }
    }
    return -1;

found:
    g.saved_crtc = drmModeGetCrtc(g.drm_fd, g.crtc_id);
    if (drm_buf_create(&g.bufs[0], g.mode.hdisplay, g.mode.vdisplay) != 0 ||
        drm_buf_create(&g.bufs[1], g.mode.hdisplay, g.mode.vdisplay) != 0) {
        return -2;
    }
    memset(g.bufs[0].pixels, 0, g.bufs[0].size);
    if (drmModeSetCrtc(g.drm_fd, g.crtc_id, g.bufs[0].fb_id, 0, 0, &g.conn_id, 1, &g.mode) != 0) {
        return -3;
    }
    g.cur_buf = 1;
    g.active_buf = -1;
    return 0;
}

// Wayland surface / xdg-shell minimal callbacks
static BcClient *find_client_by_id(int id) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.clients[i].active && g.clients[i].id == id) return &g.clients[i];
    }
    return NULL;
}

static BcClient *find_client_by_surface(struct wl_resource *surf) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.clients[i].active && g.clients[i].surface == surf) return &g.clients[i];
    }
    return NULL;
}

static void client_surface_destroy(struct wl_listener *l, void *data) {
    (void)data;
    BcClient *c = wl_container_of(l, c, surface_destroy);
    int id = c->id;
    c->active = 0;
    c->surface = NULL;
    ev_push(BC_EV_CLIENT_REMOVE, id, 0);
}

static void surf_attach(struct wl_client *cl, struct wl_resource *res, struct wl_resource *buf, int32_t x, int32_t y) {
    (void)cl; (void)x; (void)y;
    BcClient *c = find_client_by_surface(res);
    if (c) c->pending_buf = buf;
}

static void surf_damage(struct wl_client *cl, struct wl_resource *res, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)cl; (void)res; (void)x; (void)y; (void)w; (void)h;
}

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + (uint32_t)(ts.tv_nsec / 1000000));
}

static void surf_commit(struct wl_client *cl, struct wl_resource *res) {
    (void)cl;
    BcClient *c = find_client_by_surface(res);
    if (!c) return;
    int has_cb = 0;
    for (int i = 0; i < 4; i++) if (c->frame_cbs[i]) has_cb = 1;
    int new_buf = 0;
    if (c->pending_buf) {
        if (c->current_buf && c->current_buf != c->pending_buf) {
            wl_buffer_send_release(c->current_buf);
        }
        c->current_buf = c->pending_buf;
        c->pending_buf = NULL;
        new_buf = 1;
    }
    if (new_buf || has_cb) ev_push(BC_EV_DAMAGE, c->id, 0);
}

static void surf_destroy_req(struct wl_client *cl, struct wl_resource *res) {
    (void)cl;
    wl_resource_destroy(res);
}

static void surf_set_region(struct wl_client *cl, struct wl_resource *res, struct wl_resource *region) {
    (void)cl; (void)res; (void)region;
}

static void surf_set_int(struct wl_client *cl, struct wl_resource *res, int32_t v) {
    (void)cl; (void)res; (void)v;
}

static void frame_cb_destroyed(struct wl_resource *res) {
    struct wl_resource **slot = (struct wl_resource **)wl_resource_get_user_data(res);
    if (slot && *slot == res) *slot = NULL;
}

static void surf_frame(struct wl_client *cl, struct wl_resource *res, uint32_t cb_id) {
    struct wl_resource *cb = wl_resource_create(cl, &wl_callback_interface, 1, cb_id);
    if (!cb) { wl_client_post_no_memory(cl); return; }
    BcClient *c = find_client_by_surface(res);
    if (c) {
        for (int i = 0; i < 4; i++) {
            if (!c->frame_cbs[i]) {
                c->frame_cbs[i] = cb;
                wl_resource_set_implementation(cb, NULL, &c->frame_cbs[i], frame_cb_destroyed);
                return;
            }
        }
    }
    wl_resource_set_implementation(cb, NULL, NULL, NULL);
    wl_callback_send_done(cb, now_ms());
    wl_resource_destroy(cb);
}

static const struct wl_surface_interface g_surf_iface = {
    .destroy = surf_destroy_req,
    .attach = surf_attach,
    .damage = surf_damage,
    .frame = surf_frame,
    .set_opaque_region = surf_set_region,
    .set_input_region = surf_set_region,
    .commit = surf_commit,
    .set_buffer_transform = surf_set_int,
    .set_buffer_scale = surf_set_int,
    .damage_buffer = surf_damage,
};

static void comp_create_surface(struct wl_client *cl, struct wl_resource *res, uint32_t id) {
    struct wl_resource *surf = wl_resource_create(cl, &wl_surface_interface, wl_resource_get_version(res), id);
    if (!surf) { wl_client_post_no_memory(cl); return; }
    wl_resource_set_implementation(surf, &g_surf_iface, NULL, NULL);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (!g.clients[i].active) {
            memset(&g.clients[i], 0, sizeof(g.clients[i]));
            g.clients[i].active = 1;
            g.clients[i].id = ++g.next_client_id;
            g.clients[i].surface = surf;
            g.clients[i].surface_destroy.notify = client_surface_destroy;
            wl_resource_add_destroy_listener(surf, &g.clients[i].surface_destroy);
            break;
        }
    }
}

static void region_destroy_req(struct wl_client *cl, struct wl_resource *res) {
    (void)cl;
    wl_resource_destroy(res);
}

static void region_rect(struct wl_client *cl, struct wl_resource *res, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)cl; (void)res; (void)x; (void)y; (void)w; (void)h;
}

static const struct wl_region_interface g_region_iface = {
    .destroy = region_destroy_req,
    .add = region_rect,
    .subtract = region_rect,
};

static void comp_create_region(struct wl_client *cl, struct wl_resource *res, uint32_t id) {
    (void)res;
    struct wl_resource *r = wl_resource_create(cl, &wl_region_interface, 1, id);
    if (!r) { wl_client_post_no_memory(cl); return; }
    wl_resource_set_implementation(r, &g_region_iface, NULL, NULL);
}

static const struct wl_compositor_interface g_comp_iface = {
    .create_surface = comp_create_surface,
    .create_region = comp_create_region,
};

static void bind_compositor(struct wl_client *cl, void *data, uint32_t ver, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(cl, &wl_compositor_interface, ver < 4 ? ver : 4, id);
    if (r) wl_resource_set_implementation(r, &g_comp_iface, NULL, NULL);
}

static void xdg_tl_noop(struct wl_client *cl, struct wl_resource *res) { (void)cl; (void)res; }

static void xdgtl_destroy(struct wl_client *cl, struct wl_resource *res) {
    (void)cl;
    BcClient *c = (BcClient *)wl_resource_get_user_data(res);
    if (c && c->xdg_toplevel == res) c->xdg_toplevel = NULL;
    wl_resource_destroy(res);
}

static void xdgsurf_destroy(struct wl_client *cl, struct wl_resource *res) {
    (void)cl;
    BcClient *c = (BcClient *)wl_resource_get_user_data(res);
    if (c && c->xdg_surface == res) c->xdg_surface = NULL;
    wl_resource_destroy(res);
}

static void wmbase_destroy(struct wl_client *cl, struct wl_resource *res) {
    (void)cl;
    wl_resource_destroy(res);
}

static const struct xdg_toplevel_interface g_xdg_tl_iface = {
    .destroy = xdgtl_destroy,
    .set_parent = (void *)xdg_tl_noop,
    .set_title = (void *)xdg_tl_noop,
    .set_app_id = (void *)xdg_tl_noop,
    .show_window_menu = (void *)xdg_tl_noop,
    .move = (void *)xdg_tl_noop,
    .resize = (void *)xdg_tl_noop,
    .set_max_size = (void *)xdg_tl_noop,
    .set_min_size = (void *)xdg_tl_noop,
    .set_maximized = xdg_tl_noop,
    .unset_maximized = xdg_tl_noop,
    .set_fullscreen = (void *)xdg_tl_noop,
    .unset_fullscreen = xdg_tl_noop,
    .set_minimized = xdg_tl_noop,
};

static void xdg_surf_get_toplevel(struct wl_client *cl, struct wl_resource *res, uint32_t id) {
    BcClient *c = (BcClient *)wl_resource_get_user_data(res);
    struct wl_resource *tl = wl_resource_create(cl, &xdg_toplevel_interface, wl_resource_get_version(res), id);
    if (!tl) { wl_client_post_no_memory(cl); return; }
    wl_resource_set_implementation(tl, &g_xdg_tl_iface, c, NULL);
    if (c) {
        c->xdg_toplevel = tl;
        uint32_t serial = wl_display_next_serial(g.display);
        xdg_surface_send_configure(res, serial);
        ev_push(BC_EV_CLIENT_ADD, c->id, 0);
    }
}

static void xdg_surf_ack_configure(struct wl_client *cl, struct wl_resource *res, uint32_t serial) {
    (void)cl; (void)res; (void)serial;
}

static const struct xdg_surface_interface g_xdg_surf_iface = {
    .destroy = xdgsurf_destroy,
    .get_toplevel = xdg_surf_get_toplevel,
    .get_popup = (void *)xdg_tl_noop,
    .set_window_geometry = (void *)xdg_tl_noop,
    .ack_configure = xdg_surf_ack_configure,
};

static void wm_get_xdg_surface(struct wl_client *cl, struct wl_resource *res, uint32_t id, struct wl_resource *surf) {
    BcClient *c = find_client_by_surface(surf);
    struct wl_resource *xs = wl_resource_create(cl, &xdg_surface_interface, wl_resource_get_version(res), id);
    if (!xs) { wl_client_post_no_memory(cl); return; }
    wl_resource_set_implementation(xs, &g_xdg_surf_iface, c, NULL);
    if (c) c->xdg_surface = xs;
}

static void wm_pong(struct wl_client *cl, struct wl_resource *res, uint32_t serial) {
    (void)cl; (void)res; (void)serial;
}

static const struct xdg_wm_base_interface g_wm_base_iface = {
    .destroy = wmbase_destroy,
    .create_positioner = (void *)xdg_tl_noop,
    .get_xdg_surface = wm_get_xdg_surface,
    .pong = wm_pong,
};

static void bind_wm_base(struct wl_client *cl, void *data, uint32_t ver, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(cl, &xdg_wm_base_interface, ver < 2 ? ver : 2, id);
    if (r) wl_resource_set_implementation(r, &g_wm_base_iface, NULL, NULL);
}

static BcDev *dev_for(struct wl_client *cl, int create) {
    BcDev *free_slot = NULL;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.devs[i].wlc == cl) return &g.devs[i];
        if (!g.devs[i].wlc && !free_slot) free_slot = &g.devs[i];
    }
    if (create && free_slot) {
        free_slot->wlc = cl;
        free_slot->kb = NULL;
        free_slot->ptr = NULL;
        return free_slot;
    }
    return NULL;
}

static struct wl_resource *client_kb(BcClient *c) {
    if (!c || !c->surface) return NULL;
    BcDev *d = dev_for(wl_resource_get_client(c->surface), 0);
    return d ? d->kb : NULL;
}

static struct wl_resource *client_ptr(BcClient *c) {
    if (!c || !c->surface) return NULL;
    BcDev *d = dev_for(wl_resource_get_client(c->surface), 0);
    return d ? d->ptr : NULL;
}

static void dev_kb_destroyed(struct wl_resource *res) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.devs[i].kb == res) {
            g.devs[i].kb = NULL;
            if (!g.devs[i].ptr) g.devs[i].wlc = NULL;
        }
    }
}

static void dev_ptr_destroyed(struct wl_resource *res) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (g.devs[i].ptr == res) {
            g.devs[i].ptr = NULL;
            if (!g.devs[i].kb) g.devs[i].wlc = NULL;
        }
    }
}

static void send_kb_keymap(struct wl_resource *kb) {
    if (!g.xkb_keymap) return;
    char *str = xkb_keymap_get_as_string(g.xkb_keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!str) return;
    uint32_t size = (uint32_t)strlen(str) + 1u;
    int fd = memfd_create("bc-keymap", MFD_CLOEXEC);
    if (fd >= 0) {
        if (ftruncate(fd, (off_t)size) == 0) {
            void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (map != MAP_FAILED) {
                memcpy(map, str, size);
                munmap(map, size);
                wl_keyboard_send_keymap(kb, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
            }
        }
        close(fd);
    }
    free(str);
    if (wl_resource_get_version(kb) >= 4) {
        wl_keyboard_send_repeat_info(kb, 30, 350);
    }
}

static void send_kb_modifiers(struct wl_resource *kb) {
    if (!kb || !g.xkb_state) return;
    uint32_t dep = xkb_state_serialize_mods(g.xkb_state, XKB_STATE_MODS_DEPRESSED);
    uint32_t lat = xkb_state_serialize_mods(g.xkb_state, XKB_STATE_MODS_LATCHED);
    uint32_t loc = xkb_state_serialize_mods(g.xkb_state, XKB_STATE_MODS_LOCKED);
    uint32_t grp = xkb_state_serialize_layout(g.xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
    wl_keyboard_send_modifiers(kb, wl_display_next_serial(g.display), dep, lat, loc, grp);
}

static void dev_release_req(struct wl_client *cl, struct wl_resource *res) {
    (void)cl;
    wl_resource_destroy(res);
}

static void ptr_set_cursor(struct wl_client *cl, struct wl_resource *res, uint32_t serial, struct wl_resource *surf, int32_t hx, int32_t hy) {
    (void)cl; (void)res; (void)serial; (void)surf; (void)hx; (void)hy;
}

static const struct wl_pointer_interface g_ptr_iface = {
    .set_cursor = ptr_set_cursor,
    .release = dev_release_req,
};

static const struct wl_keyboard_interface g_kb_iface = {
    .release = dev_release_req,
};

static void seat_get_ptr(struct wl_client *cl, struct wl_resource *res, uint32_t id) {
    uint32_t ver = wl_resource_get_version(res);
    struct wl_resource *ptr = wl_resource_create(cl, &wl_pointer_interface, ver < 5 ? ver : 5, id);
    if (!ptr) { wl_client_post_no_memory(cl); return; }
    wl_resource_set_implementation(ptr, &g_ptr_iface, NULL, dev_ptr_destroyed);
    BcDev *d = dev_for(cl, 1);
    if (d) d->ptr = ptr;
}

static void seat_get_kb(struct wl_client *cl, struct wl_resource *res, uint32_t id) {
    uint32_t ver = wl_resource_get_version(res);
    struct wl_resource *kb = wl_resource_create(cl, &wl_keyboard_interface, ver < 5 ? ver : 5, id);
    if (!kb) { wl_client_post_no_memory(cl); return; }
    wl_resource_set_implementation(kb, &g_kb_iface, NULL, dev_kb_destroyed);
    BcDev *d = dev_for(cl, 1);
    if (d) d->kb = kb;
    send_kb_keymap(kb);
    BcClient *fc = find_client_by_id(g.focused_client_id);
    if (fc && fc->surface && wl_resource_get_client(fc->surface) == cl) {
        struct wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(kb, wl_display_next_serial(g.display), fc->surface, &keys);
        wl_array_release(&keys);
        send_kb_modifiers(kb);
    }
}

static const struct wl_seat_interface g_seat_iface = {
    .get_pointer = seat_get_ptr,
    .get_keyboard = seat_get_kb,
    .get_touch = (void *)xdg_tl_noop,
    .release = dev_release_req,
};

static void bind_seat(struct wl_client *cl, void *data, uint32_t ver, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(cl, &wl_seat_interface, ver < 5 ? ver : 5, id);
    if (!r) return;
    wl_resource_set_implementation(r, &g_seat_iface, NULL, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);
    if (wl_resource_get_version(r) >= 2) wl_seat_send_name(r, "seat0");
}

static void bind_output(struct wl_client *cl, void *data, uint32_t ver, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(cl, &wl_output_interface, ver < 2 ? ver : 2, id);
    if (!r) return;
    wl_output_send_geometry(r, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "BloodCompositor", "DRM", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, g.mode.hdisplay, g.mode.vdisplay, (int32_t)(g.mode.vrefresh * 1000));
    if (ver >= 2) wl_output_send_done(r);
}

int32_t bc_init(void) {
    memset(&g, 0, sizeof(g));
    g.drm_fd = -1;
    g.drm_dev_id = -1;
    g.active_buf = -1;

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    g.seat = libseat_open_seat(&g_seat_listener, NULL);
    if (!g.seat) {
        fprintf(stderr, "bc: failed to open libseat session (are you on a TTY with seatd or logind?)\n");
        return -1;
    }
    while (!g.seat_active) {
        if (libseat_dispatch(g.seat, 100) < 0) return -2;
    }

    int drc = setup_drm();
    if (drc != 0) {
        fprintf(stderr, "bc: failed to initialize DRM/KMS output (code %d)\n", drc);
        libseat_close_seat(g.seat);
        return -3;
    }

    g.cursor_x = g.mode.hdisplay / 2;
    g.cursor_y = g.mode.vdisplay / 2;
    g.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    g.xkb_keymap = xkb_keymap_new_from_names(g.xkb_ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (g.xkb_keymap) g.xkb_state = xkb_state_new(g.xkb_keymap);

    g.udev = udev_new();
    g.libinput = libinput_udev_create_context(&g_li_iface, NULL, g.udev);
    if (g.libinput) libinput_udev_assign_seat(g.libinput, libseat_seat_name(g.seat));

    g.display = wl_display_create();
    if (!g.display) return -4;

    const char *sock = wl_display_add_socket_auto(g.display);
    if (!sock) return -5;
    snprintf(g.socket_name, sizeof(g.socket_name), "%s", sock);
    setenv("WAYLAND_DISPLAY", g.socket_name, 1);

    wl_display_init_shm(g.display);
    wl_global_create(g.display, &wl_compositor_interface, 4, NULL, bind_compositor);
    wl_global_create(g.display, &xdg_wm_base_interface, 2, NULL, bind_wm_base);
    wl_global_create(g.display, &wl_seat_interface, 5, NULL, bind_seat);
    wl_global_create(g.display, &wl_output_interface, 2, NULL, bind_output);
    return 0;
}

void bc_shutdown(void) {
    if (g.display) wl_display_destroy(g.display);
    if (g.libinput) libinput_unref(g.libinput);
    if (g.udev) udev_unref(g.udev);
    if (g.xkb_state) xkb_state_unref(g.xkb_state);
    if (g.xkb_keymap) xkb_keymap_unref(g.xkb_keymap);
    if (g.xkb_ctx) xkb_context_unref(g.xkb_ctx);
    if (g.saved_crtc && g.drm_fd >= 0) {
        drmModeSetCrtc(g.drm_fd, g.saved_crtc->crtc_id, g.saved_crtc->buffer_id, g.saved_crtc->x, g.saved_crtc->y, &g.conn_id, 1, &g.saved_crtc->mode);
        drmModeFreeCrtc(g.saved_crtc);
    }
    if (g.drm_fd >= 0) {
        drm_buf_destroy(&g.bufs[0]);
        drm_buf_destroy(&g.bufs[1]);
        close(g.drm_fd);
    }
    if (g.seat) {
        if (g.drm_dev_id >= 0) libseat_close_device(g.seat, g.drm_dev_id);
        libseat_close_seat(g.seat);
    }
    memset(&g, 0, sizeof(g));
}

const char *bc_socket_name(void) { return g.socket_name; }
int32_t bc_output_w(void) { return g.mode.hdisplay; }
int32_t bc_output_h(void) { return g.mode.vdisplay; }

static void handle_key_event(struct libinput_event_keyboard *kev) {
    uint32_t key = libinput_event_keyboard_get_key(kev);
    enum libinput_key_state st = libinput_event_keyboard_get_key_state(kev);
    if (g.xkb_state) {
        xkb_state_update_key(g.xkb_state, key + 8, st == LIBINPUT_KEY_STATE_PRESSED ? XKB_KEY_DOWN : XKB_KEY_UP);
        g.mods_super = (uint32_t)xkb_state_mod_name_is_active(g.xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE);
        g.mods_ctrl = (uint32_t)xkb_state_mod_name_is_active(g.xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE);
        g.mods_alt = (uint32_t)xkb_state_mod_name_is_active(g.xkb_state, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE);
        g.mods_shift = (uint32_t)xkb_state_mod_name_is_active(g.xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE);

        if (st == LIBINPUT_KEY_STATE_PRESSED) {
            xkb_keysym_t sym = xkb_state_key_get_one_sym(g.xkb_state, key + 8);
            if (g.mods_ctrl && g.mods_alt && sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
                libseat_switch_session(g.seat, (int)(sym - XKB_KEY_XF86Switch_VT_1 + 1));
                return;
            }
            if (g.mods_super) {
                if (sym == XKB_KEY_Return) { ev_push(BC_EV_ACTION, BC_ACT_SPAWN_TERM, 0); return; }
                if (sym == XKB_KEY_q || sym == XKB_KEY_Q) { ev_push(BC_EV_ACTION, BC_ACT_CLOSE, 0); return; }
                if (sym == XKB_KEY_j || sym == XKB_KEY_J) { ev_push(BC_EV_ACTION, BC_ACT_FOCUS_NEXT, 0); return; }
                if (sym == XKB_KEY_k || sym == XKB_KEY_K) { ev_push(BC_EV_ACTION, BC_ACT_FOCUS_PREV, 0); return; }
                if (sym == XKB_KEY_l || sym == XKB_KEY_L) { ev_push(BC_EV_ACTION, BC_ACT_TOGGLE_LAYOUT, 0); return; }
                if (sym == XKB_KEY_v || sym == XKB_KEY_V) { ev_push(BC_EV_ACTION, BC_ACT_TOGGLE_FLOAT, 0); return; }
                if (g.mods_shift && (sym == XKB_KEY_e || sym == XKB_KEY_E)) { ev_push(BC_EV_ACTION, BC_ACT_QUIT, 0); return; }
                if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9) {
                    int ws = (int)(sym - XKB_KEY_0);
                    ev_push(BC_EV_ACTION, g.mods_shift ? BC_ACT_WS_MOVE : BC_ACT_WS_SWITCH, ws);
                    return;
                }
            }
        }
    }
    BcClient *fc = find_client_by_id(g.focused_client_id);
    struct wl_resource *fkb = client_kb(fc);
    if (fkb) {
        send_kb_modifiers(fkb);
        uint32_t serial = wl_display_next_serial(g.display);
        wl_keyboard_send_key(fkb, serial, now_ms(), key, st == LIBINPUT_KEY_STATE_PRESSED ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
    }
}

static BcClient *client_at(int32_t x, int32_t y) {
    for (int i = MAX_CLIENTS - 1; i >= 0; i--) {
        BcClient *c = &g.clients[i];
        if (c->active && x >= c->x && x < c->x + c->w && y >= c->y && y < c->y + c->h) {
            return c;
        }
    }
    return NULL;
}

static void handle_pointer_motion(struct libinput_event_pointer *pev) {
    double dx = libinput_event_pointer_get_dx(pev);
    double dy = libinput_event_pointer_get_dy(pev);
    g.cursor_x += (int32_t)dx;
    g.cursor_y += (int32_t)dy;
    if (g.cursor_x < 0) g.cursor_x = 0;
    if (g.cursor_y < 0) g.cursor_y = 0;
    if (g.cursor_x >= g.mode.hdisplay) g.cursor_x = g.mode.hdisplay - 1;
    if (g.cursor_y >= g.mode.vdisplay) g.cursor_y = g.mode.vdisplay - 1;

    BcClient *hit = client_at(g.cursor_x, g.cursor_y);
    int hit_id = hit ? hit->id : 0;
    if (hit_id != g.hovered_client_id) {
        BcClient *prev = find_client_by_id(g.hovered_client_id);
        struct wl_resource *pptr = client_ptr(prev);
        if (pptr && prev->surface) {
            wl_pointer_send_leave(pptr, wl_display_next_serial(g.display), prev->surface);
            if (wl_resource_get_version(pptr) >= 5) wl_pointer_send_frame(pptr);
        }
        struct wl_resource *hptr = client_ptr(hit);
        if (hptr && hit->surface) {
            wl_fixed_t lx = wl_fixed_from_int(g.cursor_x - hit->x);
            wl_fixed_t ly = wl_fixed_from_int(g.cursor_y - hit->y);
            wl_pointer_send_enter(hptr, wl_display_next_serial(g.display), hit->surface, lx, ly);
            if (wl_resource_get_version(hptr) >= 5) wl_pointer_send_frame(hptr);
        }
        g.hovered_client_id = hit_id;
    } else if (hit && client_ptr(hit)) {
        struct wl_resource *hptr = client_ptr(hit);
        wl_fixed_t lx = wl_fixed_from_int(g.cursor_x - hit->x);
        wl_fixed_t ly = wl_fixed_from_int(g.cursor_y - hit->y);
        wl_pointer_send_motion(hptr, now_ms(), lx, ly);
        if (wl_resource_get_version(hptr) >= 5) wl_pointer_send_frame(hptr);
    }
    ev_push(BC_EV_DAMAGE, 0, 0);
}

static void handle_pointer_button(struct libinput_event_pointer *pev) {
    uint32_t btn = libinput_event_pointer_get_button(pev);
    enum libinput_button_state st = libinput_event_pointer_get_button_state(pev);
    BcClient *hit = client_at(g.cursor_x, g.cursor_y);
    struct wl_resource *bptr = client_ptr(hit);
    if (bptr) {
        wl_pointer_send_button(bptr, wl_display_next_serial(g.display), now_ms(), btn,
            st == LIBINPUT_BUTTON_STATE_PRESSED ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED);
        if (wl_resource_get_version(bptr) >= 5) wl_pointer_send_frame(bptr);
    }
}

int32_t bc_poll_event(int32_t *out_a, int32_t *out_b) {
    if (g_sig_quit || g.quit) return BC_EV_QUIT;
    if (g.ev_head != g.ev_tail) {
        BcEvent e = g.evq[g.ev_head];
        g.ev_head = (g.ev_head + 1) % EV_QUEUE_CAP;
        if (out_a) *out_a = e.a;
        if (out_b) *out_b = e.b;
        return e.kind;
    }

    struct pollfd pfds[4];
    pfds[0].fd = wl_event_loop_get_fd(wl_display_get_event_loop(g.display));
    pfds[0].events = POLLIN;
    pfds[1].fd = g.libinput ? libinput_get_fd(g.libinput) : -1;
    pfds[1].events = POLLIN;
    pfds[2].fd = libseat_get_fd(g.seat);
    pfds[2].events = POLLIN;
    pfds[3].fd = g.drm_fd;
    pfds[3].events = POLLIN;

    wl_display_flush_clients(g.display);
    int rc = poll(pfds, 4, 16);
    if (rc > 0) {
        if (pfds[2].revents & POLLIN) libseat_dispatch(g.seat, 0);
        if (pfds[3].revents & POLLIN) {
            drmEventContext dctx;
            memset(&dctx, 0, sizeof(dctx));
            dctx.version = 2;
            dctx.page_flip_handler = page_flip_handler;
            drmHandleEvent(g.drm_fd, &dctx);
        }
        if (pfds[0].revents & POLLIN) wl_event_loop_dispatch(wl_display_get_event_loop(g.display), 0);
        if (g.libinput && (pfds[1].revents & POLLIN)) {
            libinput_dispatch(g.libinput);
            struct libinput_event *ev;
            while ((ev = libinput_get_event(g.libinput)) != NULL) {
                enum libinput_event_type t = libinput_event_get_type(ev);
                if (t == LIBINPUT_EVENT_KEYBOARD_KEY) {
                    handle_key_event(libinput_event_get_keyboard_event(ev));
                } else if (t == LIBINPUT_EVENT_POINTER_MOTION) {
                    handle_pointer_motion(libinput_event_get_pointer_event(ev));
                } else if (t == LIBINPUT_EVENT_POINTER_BUTTON) {
                    handle_pointer_button(libinput_event_get_pointer_event(ev));
                }
                libinput_event_destroy(ev);
            }
        }
    }
    if (g.ev_head != g.ev_tail) {
        BcEvent e = g.evq[g.ev_head];
        g.ev_head = (g.ev_head + 1) % EV_QUEUE_CAP;
        if (out_a) *out_a = e.a;
        if (out_b) *out_b = e.b;
        return e.kind;
    }
    return BC_EV_NONE;
}

int32_t bc_client_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) if (g.clients[i].active) n++;
    return n;
}

void bc_configure_client(int32_t id, int32_t x, int32_t y, int32_t w, int32_t h) {
    BcClient *c = find_client_by_id(id);
    if (!c) return;
    c->x = x; c->y = y; c->w = w; c->h = h;
    if (c->xdg_toplevel) {
        struct wl_array states;
        wl_array_init(&states);
        xdg_toplevel_send_configure(c->xdg_toplevel, w, h, &states);
        wl_array_release(&states);
    }
    if (c->xdg_surface) {
        xdg_surface_send_configure(c->xdg_surface, wl_display_next_serial(g.display));
    }
}

void bc_close_client(int32_t id) {
    BcClient *c = find_client_by_id(id);
    if (c && c->xdg_toplevel) xdg_toplevel_send_close(c->xdg_toplevel);
}

void bc_set_focus(int32_t id) {
    if (id == g.focused_client_id) return;
    BcClient *prev = find_client_by_id(g.focused_client_id);
    struct wl_resource *pkb = client_kb(prev);
    if (pkb && prev->surface) {
        wl_keyboard_send_leave(pkb, wl_display_next_serial(g.display), prev->surface);
    }
    g.focused_client_id = id;
    BcClient *next = find_client_by_id(id);
    struct wl_resource *nkb = client_kb(next);
    if (nkb && next->surface) {
        struct wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(nkb, wl_display_next_serial(g.display), next->surface, &keys);
        wl_array_release(&keys);
        send_kb_modifiers(nkb);
    }
}

static void fill_rect(DrmBuf *b, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t color) {
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w > b->width ? b->width : x + w;
    int32_t y1 = y + h > b->height ? b->height : y + h;
    uint32_t stride_px = b->pitch / 4;
    for (int32_t py = y0; py < y1; py++) {
        uint32_t *row = b->pixels + (size_t)py * stride_px;
        for (int32_t px = x0; px < x1; px++) row[px] = color;
    }
}

int32_t bc_begin_frame(uint32_t bg_rgb) {
    if (!g.seat_active || g.drm_fd < 0 || g.flip_pending) return 0;
    if (g.modeset_needed) {
        DrmBuf *cb = &g.bufs[g.cur_buf];
        if (drmModeSetCrtc(g.drm_fd, g.crtc_id, cb->fb_id, 0, 0, &g.conn_id, 1, &g.mode) == 0) {
            g.modeset_needed = 0;
        } else {
            return 0;
        }
    }
    DrmBuf *b = &g.bufs[g.cur_buf];
    g.active_buf = g.cur_buf;
    for (int i = 0; i < MAX_CLIENTS; i++) g.clients[i].drawn = 0;
    fill_rect(b, 0, 0, b->width, b->height, bg_rgb & 0x00FFFFFFu);
    return 1;
}

void bc_draw_border(int32_t x, int32_t y, int32_t w, int32_t h, int32_t bw, uint32_t color_rgb) {
    if (g.active_buf < 0 || bw <= 0) return;
    DrmBuf *b = &g.bufs[g.active_buf];
    uint32_t c = color_rgb & 0x00FFFFFFu;
    fill_rect(b, x - bw, y - bw, w + bw * 2, bw, c);
    fill_rect(b, x - bw, y + h, w + bw * 2, bw, c);
    fill_rect(b, x - bw, y, bw, h, c);
    fill_rect(b, x + w, y, bw, h, c);
}

void bc_draw_client(int32_t id, int32_t dst_x, int32_t dst_y, int32_t dst_w, int32_t dst_h) {
    if (g.active_buf < 0) return;
    BcClient *c = find_client_by_id(id);
    if (!c) return;
    c->drawn = 1;
    if (!c->current_buf) return;
    struct wl_shm_buffer *sb = wl_shm_buffer_get(c->current_buf);
    if (!sb) return;
    DrmBuf *b = &g.bufs[g.active_buf];
    wl_shm_buffer_begin_access(sb);
    int32_t sw = wl_shm_buffer_get_width(sb);
    int32_t sh = wl_shm_buffer_get_height(sb);
    int32_t sstride = wl_shm_buffer_get_stride(sb) / 4;
    uint32_t *src = (uint32_t *)wl_shm_buffer_get_data(sb);
    uint32_t dstride = b->pitch / 4;
    int32_t cw = sw < dst_w ? sw : dst_w;
    int32_t ch = sh < dst_h ? sh : dst_h;
    for (int32_t py = 0; py < ch; py++) {
        int32_t dy = dst_y + py;
        if (dy < 0 || dy >= b->height) continue;
        uint32_t *drow = b->pixels + (size_t)dy * dstride;
        const uint32_t *srow = src + (size_t)py * (size_t)sstride;
        for (int32_t px = 0; px < cw; px++) {
            int32_t dx = dst_x + px;
            if (dx >= 0 && dx < b->width) drow[dx] = srow[px] & 0x00FFFFFFu;
        }
    }
    wl_shm_buffer_end_access(sb);
}

static void draw_cursor(DrmBuf *b, int32_t cx, int32_t cy) {
    static const uint8_t shape[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 5, 4, 3, 2 };
    uint32_t stride_px = b->pitch / 4;
    for (int32_t dy = 0; dy < 12; dy++) {
        int32_t py = cy + dy;
        if (py < 0 || py >= b->height) continue;
        uint32_t *row = b->pixels + (size_t)py * stride_px;
        for (int32_t dx = 0; dx < shape[dy]; dx++) {
            int32_t px = cx + dx;
            if (px < 0 || px >= b->width) continue;
            int is_edge = (dx == 0 || dx == shape[dy] - 1 || dy == 0 || dy == 11);
            row[px] = is_edge ? 0x00fafafaU : 0x00dc2626U;
        }
    }
}

static void page_flip_handler(int fd, unsigned int seq, unsigned int sec, unsigned int usec, void *data) {
    (void)fd; (void)seq; (void)sec; (void)usec; (void)data;
    g.flip_pending = 0;
    uint32_t t = now_ms();
    for (int i = 0; i < MAX_CLIENTS; i++) {
        BcClient *c = &g.clients[i];
        if (!c->active || !c->drawn) continue;
        for (int k = 0; k < 4; k++) {
            struct wl_resource *cb = c->frame_cbs[k];
            if (cb) {
                c->frame_cbs[k] = NULL;
                wl_callback_send_done(cb, t);
                wl_resource_destroy(cb);
            }
        }
    }
}

void bc_end_frame(void) {
    if (g.active_buf < 0) return;
    DrmBuf *b = &g.bufs[g.active_buf];
    draw_cursor(b, g.cursor_x, g.cursor_y);
    if (drmModePageFlip(g.drm_fd, g.crtc_id, b->fb_id, DRM_MODE_PAGE_FLIP_EVENT, NULL) == 0) {
        g.flip_pending = 1;
        g.cur_buf = g.active_buf ^ 1;
    }
    g.active_buf = -1;
}

void bc_spawn(const char *prog) {
    if (!prog || !prog[0]) return;
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            setsid();
            setenv("WAYLAND_DISPLAY", g.socket_name, 1);
            char *argv[] = { (char *)prog, NULL };
            execvp(prog, argv);
            _exit(127);
        }
        _exit(0);
    } else if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
    }
}
