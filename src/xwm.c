#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <time.h>
#include <xcb/xcb.h>

#include <wlr/render/pass.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/xwayland/xwayland.h>

#include "dynscope.h"
#include "host.h"
#include "server.h"
#include "xcursor.h"
#include "xwm.h"

#define MAX_DRAWN_SURFACES 64
#define SYSTEM_TRAY_REQUEST_DOCK 0
#define XEMBED_EMBEDDED_NOTIFY 0
#define XEMBED_VERSION 0
#define TRAY_ICON_MAX_SIZE 64

struct xwindow {
  struct xwm *xwm;
  struct wlr_xwayland_surface *xs;
  uint64_t sequence;
  bool is_tray;
  struct wl_listener destroy;
  struct wl_listener map_request;
  struct wl_listener associate;
  struct wl_listener dissociate;
  struct wl_listener request_activate;
  struct wl_listener request_configure;
  struct wl_listener set_title;
  struct wl_listener set_class;
  struct wl_listener set_window_type;
  struct wl_list link;
};

struct xwm {
  struct server *server;
  struct wl_listener new_surface;
  struct wl_list windows;
  struct wlr_xwayland_surface *focus;
  uint64_t next_sequence;
  bool closing;
  xcb_window_t tray_window;
  xcb_atom_t atom_tray_selection;
  xcb_atom_t atom_tray_opcode;
  xcb_atom_t atom_tray_orientation;
  xcb_atom_t atom_tray_visual;
  xcb_atom_t atom_xembed;
  xcb_atom_t atom_xembed_info;
  xcb_atom_t atom_manager;
};

static struct xwindow *xwindow_find(struct xwm *xwm,
                                    struct wlr_xwayland_surface *xs);

static xcb_connection_t *xwm_xcb_conn(const struct xwm *xwm) {
  if (xwm == NULL || xwm->server == NULL || xwm->server->xwayland == NULL)
    return NULL;
  return wlr_xwayland_get_xwm_connection(xwm->server->xwayland);
}

static bool xwindow_is_wine_tray(const struct wlr_xwayland_surface *xs) {
  if (xs->title != NULL && strcmp(xs->title, "Wine System Tray") == 0)
    return true;
  if (xs->class != NULL && strcasecmp(xs->class, "explorer.exe") == 0) {
    if (xs->skip_taskbar || xs->title == NULL || xs->title[0] == '\0' ||
        (xs->width > 0 && xs->width <= TRAY_ICON_MAX_SIZE && xs->height > 0 &&
         xs->height <= TRAY_ICON_MAX_SIZE))
      return true;
  }
  return false;
}

static bool xwindow_is_ignored(const struct xwm *xwm,
                               const struct xwindow *win) {
  if (win == NULL)
    return false;
  const struct wlr_xwayland_surface *xs = win->xs;
  if (win->is_tray)
    return true;
  if (xwm->tray_window != XCB_WINDOW_NONE && xs->window_id == xwm->tray_window)
    return true;
  if (wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DOCK) ||
      wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DESKTOP) ||
      wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NOTIFICATION))
    return true;
  if (xwindow_is_wine_tray(xs))
    return true;
  return false;
}

static bool xwindow_can_focus(const struct xwm *xwm,
                              const struct xwindow *win) {
  if (win == NULL || xwindow_is_ignored(xwm, win))
    return false;
  const struct wlr_xwayland_surface *xs = win->xs;
  if (xs->override_redirect)
    return false;
  if (wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLBAR) ||
      wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_MENU) ||
      wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DROPDOWN_MENU) ||
      wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_POPUP_MENU) ||
      wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_TOOLTIP) ||
      wlr_xwayland_surface_has_window_type(
          xs, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_COMBO) ||
      wlr_xwayland_surface_has_window_type(xs,
                                           WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DND))
    return false;
  return true;
}

static bool xwindow_has_xembed_info(struct xwm *xwm, xcb_window_t window_id) {
  xcb_connection_t *conn = xwm_xcb_conn(xwm);
  if (conn == NULL || xwm->atom_xembed_info == XCB_ATOM_NONE)
    return false;
  xcb_get_property_cookie_t cookie =
      xcb_get_property(conn, 0, window_id, xwm->atom_xembed_info,
                       XCB_GET_PROPERTY_TYPE_ANY, 0, 2);
  xcb_get_property_reply_t *reply = xcb_get_property_reply(conn, cookie, NULL);
  if (reply == NULL)
    return false;
  bool present = reply->type != XCB_ATOM_NONE && reply->value_len > 0;
  free(reply);
  return present;
}

static void keyboard_focus(struct xwm *xwm, struct wlr_xwayland_surface *xs) {
  if (xs == NULL || xs->surface == NULL || !xs->surface->mapped)
    return;
  struct wlr_keyboard *keyboard = &xwm->server->keyboard;
  wlr_xwayland_surface_activate(xs, true);
  wlr_seat_keyboard_notify_enter(xwm->server->seat, xs->surface,
                                 keyboard->keycodes, keyboard->num_keycodes,
                                 &keyboard->modifiers);
  server_constrain_focused(xwm->server);
}

static void claim_focus(struct xwm *xwm, struct wlr_xwayland_surface *xs) {
  if (xs == NULL || xs->override_redirect)
    return;
  struct xwindow *win = xwindow_find(xwm, xs);
  if (win == NULL || !xwindow_can_focus(xwm, win))
    return;
  xwm->focus = xs;
  const char *title =
      xs->title != NULL && xs->title[0] != '\0' ? xs->title : "dynscope";
  host_set_title(xwm->server->ds, title);
  keyboard_focus(xwm, xs);
  dynscope_log_debug("dynscope: focus window %p \"%s\" %ux%u\n", (void *)xs,
                     title, xs->width, xs->height);
}

static struct wlr_xwayland_surface *pick_focus(struct xwm *xwm) {
  struct xwindow *win;
  struct wlr_xwayland_surface *best = NULL;
  uint64_t best_seq = 0;
  wl_list_for_each(win, &xwm->windows, link) {
    struct wlr_xwayland_surface *xs = win->xs;
    if (!xwindow_can_focus(xwm, win) || xs->surface == NULL ||
        !xs->surface->mapped)
      continue;
    if (best == NULL || win->sequence >= best_seq) {
      best = xs;
      best_seq = win->sequence;
    }
  }
  return best;
}

static void xwm_refocus_next(struct xwm *xwm) {
  struct wlr_xwayland_surface *next = pick_focus(xwm);
  if (next != NULL) {
    claim_focus(xwm, next);
  } else {
    host_set_title(xwm->server->ds, "dynscope");
    wlr_seat_keyboard_notify_clear_focus(xwm->server->seat);
    server_constrain_focused(xwm->server);
  }
}

static void xwm_drop_focus_if_current(struct xwm *xwm,
                                      struct wlr_xwayland_surface *xs) {
  if (xwm->focus != xs)
    return;
  xwm->focus = NULL;
  xwm_refocus_next(xwm);
}

static struct wlr_xwayland_surface *xwm_focus_window(struct xwm *xwm) {
  if (xwm->focus != NULL) {
    struct xwindow *win = xwindow_find(xwm, xwm->focus);
    if (win != NULL && xwindow_can_focus(xwm, win) &&
        xwm->focus->surface != NULL && xwm->focus->surface->mapped)
      return xwm->focus;
  }
  return pick_focus(xwm);
}

static void xwindow_raise(struct xwm *xwm, struct xwindow *win) {
  wl_list_remove(&win->link);
  wl_list_insert(xwm->windows.prev, &win->link);
}

static struct xwindow *xwindow_find(struct xwm *xwm,
                                    struct wlr_xwayland_surface *xs) {
  struct xwindow *win;
  wl_list_for_each(win, &xwm->windows, link) {
    if (win->xs == xs)
      return win;
  }
  return NULL;
}

static struct xwindow *xwindow_find_by_id(struct xwm *xwm,
                                          xcb_window_t window_id) {
  struct xwindow *win;
  wl_list_for_each(win, &xwm->windows, link) {
    if (win->xs->window_id == window_id)
      return win;
  }
  return NULL;
}

static void xwindow_remove(struct xwindow *win) {
  wl_list_remove(&win->destroy.link);
  wl_list_remove(&win->map_request.link);
  wl_list_remove(&win->associate.link);
  wl_list_remove(&win->dissociate.link);
  wl_list_remove(&win->request_activate.link);
  wl_list_remove(&win->request_configure.link);
  wl_list_remove(&win->set_title.link);
  wl_list_remove(&win->set_class.link);
  wl_list_remove(&win->set_window_type.link);
  wl_list_remove(&win->link);
  free(win);
}

static void handle_destroy(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, destroy);
  struct xwm *xwm = win->xwm;
  struct wlr_xwayland_surface *xs = data;
  (void)xs;

  dynscope_log_debug("dynscope: window %p destroyed\n", (void *)win->xs);

  bool was_focused = (xwm->focus == win->xs);
  if (was_focused)
    xwm->focus = NULL;

  xwindow_remove(win);

  if (was_focused || xwm->focus == NULL)
    xwm_refocus_next(xwm);

  if (xwm->closing) {
    bool any_mapped = false;
    wl_list_for_each(win, &xwm->windows, link) {
      if (!win->xs->override_redirect && win->xs->surface != NULL &&
          win->xs->surface->mapped && !xwindow_is_ignored(xwm, win)) {
        any_mapped = true;
        break;
      }
    }
    if (!any_mapped)
      dynscope_close(xwm->server->ds);
  }
}

static void handle_map_request(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, map_request);
  struct wlr_xwayland_surface *xs = win->xs;
  (void)data;
  struct xwm *xwm = win->xwm;

  if (xs->override_redirect)
    return;

  if (!win->is_tray && xwindow_has_xembed_info(xwm, xs->window_id))
    win->is_tray = true;

  if (xwindow_is_ignored(xwm, win)) {
    dynscope_log_debug(
        "dynscope: ignoring tray/non-app window %p \"%s\" class=\"%s\"\n",
        (void *)xs, xs->title != NULL ? xs->title : "",
        xs->class != NULL ? xs->class : "");
    return;
  }

  int sw =
      xwm->server->output != NULL ? xwm->server->output->width : DEFAULT_WIDTH;
  int sh = xwm->server->output != NULL ? xwm->server->output->height
                                       : DEFAULT_HEIGHT;

  uint16_t w = xs->width > 0 ? xs->width : (uint16_t)sw;
  uint16_t h = xs->height > 0 ? xs->height : (uint16_t)sh;
  int16_t x = xs->x;
  int16_t y = xs->y;

  if (xs->fullscreen || (xs->width == 0 && xs->height == 0) ||
      (w >= (uint16_t)sw && h >= (uint16_t)sh)) {
    x = 0;
    y = 0;
    w = (uint16_t)sw;
    h = (uint16_t)sh;
  } else if (x == 0 && y == 0) {
    x = (int16_t)((sw - (int)w) / 2);
    y = (int16_t)((sh - (int)h) / 2);
  }

  wlr_xwayland_surface_configure(xs, x, y, w, h);
  dynscope_log_debug(
      "dynscope: window %p map request \"%s\" configure %ux%u at %d,%d\n",
      (void *)xs, xs->title != NULL ? xs->title : "", w, h, x, y);

  if (!xwindow_can_focus(xwm, win))
    return;

  win->sequence = ++xwm->next_sequence;
  xwindow_raise(xwm, win);
  if (xwm->windows.next != xwm->windows.prev)
    wlr_xwayland_surface_restack(xs, NULL, XCB_STACK_MODE_ABOVE);
  claim_focus(xwm, xs);

  if (w >= (uint16_t)sw && h >= (uint16_t)sh)
    host_set_initial_size(xwm->server->ds, sw, sh);
  else
    host_set_initial_size(xwm->server->ds, (int)w, (int)h);
}

static void handle_associate(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, associate);
  struct wlr_xwayland_surface *xs = win->xs;
  struct xwm *xwm = win->xwm;

  (void)data;
  dynscope_log_debug("dynscope: window %p associate\n", (void *)xs);
  if (!win->is_tray && xwindow_has_xembed_info(xwm, xs->window_id))
    win->is_tray = true;
  if (!xwindow_can_focus(xwm, win))
    return;
  if (xwm->focus == NULL || xwm->focus == xs)
    claim_focus(xwm, xs);
}

static void handle_dissociate(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, dissociate);
  struct xwm *xwm = win->xwm;
  (void)data;

  dynscope_log_debug("dynscope: window %p dissociate\n", (void *)win->xs);
  xwm_drop_focus_if_current(xwm, win->xs);
}

static void handle_request_activate(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, request_activate);
  struct wlr_xwayland_surface *xs = win->xs;
  (void)data;
  if (!xwindow_can_focus(win->xwm, win))
    return;
  dynscope_log_debug("dynscope: window %p request_activate\n", (void *)xs);
  win->sequence = ++win->xwm->next_sequence;
  xwindow_raise(win->xwm, win);
  if (win->xwm->windows.next != win->xwm->windows.prev)
    wlr_xwayland_surface_restack(xs, NULL, XCB_STACK_MODE_ABOVE);
  claim_focus(win->xwm, xs);
}

static void handle_request_configure(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, request_configure);
  struct wlr_xwayland_surface_configure_event *event = data;
  struct xwm *xwm = win->xwm;

  if (xwindow_is_ignored(xwm, win))
    return;

  wlr_xwayland_surface_configure(win->xs, event->x, event->y, event->width,
                                 event->height);
  dynscope_log_debug("dynscope: window %p configure request %ux%u at %d,%d\n",
                     (void *)win->xs, event->width, event->height, event->x,
                     event->y);

  if (win->xs == xwm->focus && win->xs->fullscreen && event->width > 0 &&
      event->height > 0)
    server_update_output_mode(xwm->server, (int)event->width,
                              (int)event->height);
}

static void handle_window_metadata_update(struct xwindow *win) {
  struct xwm *xwm = win->xwm;
  if (!xwindow_can_focus(xwm, win)) {
    xwm_drop_focus_if_current(xwm, win->xs);
    return;
  }
  if (xwm->focus == win->xs) {
    const char *title = win->xs->title != NULL && win->xs->title[0] != '\0'
                            ? win->xs->title
                            : "dynscope";
    host_set_title(xwm->server->ds, title);
  }
}

static void handle_set_title(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, set_title);
  (void)data;
  handle_window_metadata_update(win);
}

static void handle_set_class(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, set_class);
  (void)data;
  handle_window_metadata_update(win);
}

static void handle_set_window_type(struct wl_listener *listener, void *data) {
  struct xwindow *win = wl_container_of(listener, win, set_window_type);
  (void)data;
  handle_window_metadata_update(win);
}

static void handle_new_surface(struct wl_listener *listener, void *data) {
  struct xwm *xwm = wl_container_of(listener, xwm, new_surface);
  struct wlr_xwayland_surface *xs = data;

  if (xwm->tray_window != XCB_WINDOW_NONE && xs->window_id == xwm->tray_window)
    return;

  dynscope_log_debug("dynscope: new xwayland surface %p title=\"%s\" "
                     "class=\"%s\" override_redirect=%d\n",
                     (void *)xs, xs->title != NULL ? xs->title : "",
                     xs->class != NULL ? xs->class : "", xs->override_redirect);

  struct xwindow *win = calloc(1, sizeof(*win));
  if (win == NULL)
    return;
  win->xwm = xwm;
  win->xs = xs;
  win->sequence = ++xwm->next_sequence;
  win->destroy.notify = handle_destroy;
  wl_signal_add(&xs->events.destroy, &win->destroy);
  win->map_request.notify = handle_map_request;
  wl_signal_add(&xs->events.map_request, &win->map_request);
  win->associate.notify = handle_associate;
  wl_signal_add(&xs->events.associate, &win->associate);
  win->dissociate.notify = handle_dissociate;
  wl_signal_add(&xs->events.dissociate, &win->dissociate);
  win->request_activate.notify = handle_request_activate;
  wl_signal_add(&xs->events.request_activate, &win->request_activate);
  win->request_configure.notify = handle_request_configure;
  wl_signal_add(&xs->events.request_configure, &win->request_configure);
  win->set_title.notify = handle_set_title;
  wl_signal_add(&xs->events.set_title, &win->set_title);
  win->set_class.notify = handle_set_class;
  wl_signal_add(&xs->events.set_class, &win->set_class);
  win->set_window_type.notify = handle_set_window_type;
  wl_signal_add(&xs->events.set_window_type, &win->set_window_type);
  wl_list_insert(xwm->windows.prev, &win->link);
}

static void draw_surface_tree(struct wlr_render_pass *pass,
                              struct wlr_surface *surface, double base_x,
                              double base_y, double scale,
                              struct wlr_surface **drawn, int *ndrawn) {
  if (surface == NULL)
    return;

  struct wlr_subsurface *sub;
  wl_list_for_each(sub, &surface->current.subsurfaces_below, current.link) {
    double sx = base_x + (double)sub->current.x * scale;
    double sy = base_y + (double)sub->current.y * scale;
    draw_surface_tree(pass, sub->surface, sx, sy, scale, drawn, ndrawn);
  }

  struct wlr_texture *texture = wlr_surface_get_texture(surface);
  if (texture != NULL) {
    struct wlr_fbox src;
    wlr_surface_get_buffer_source_box(surface, &src);
    double w =
        surface->current.width > 0 ? (double)surface->current.width : src.width;
    double h = surface->current.height > 0 ? (double)surface->current.height
                                           : src.height;
    int dw = (int)(w * scale + 0.5);
    int dh = (int)(h * scale + 0.5);
    if (dw > 0 && dh > 0) {
      struct wlr_linux_drm_syncobj_surface_v1_state *sync_state =
          wlr_linux_drm_syncobj_v1_get_surface_state(surface);
      struct wlr_render_texture_options options = {
          .texture = texture,
          .src_box = src,
          .dst_box =
              {
                  (int)(base_x + 0.5),
                  (int)(base_y + 0.5),
                  dw,
                  dh,
              },
          .wait_timeline =
              sync_state != NULL ? sync_state->acquire_timeline : NULL,
          .wait_point = sync_state != NULL ? sync_state->acquire_point : 0,
      };
      wlr_render_pass_add_texture(pass, &options);
    }
  }
  if (*ndrawn < MAX_DRAWN_SURFACES) {
    bool exists = false;
    for (int i = 0; i < *ndrawn; i++) {
      if (drawn[i] == surface) {
        exists = true;
        break;
      }
    }
    if (!exists)
      drawn[(*ndrawn)++] = surface;
  }

  wl_list_for_each(sub, &surface->current.subsurfaces_above, current.link) {
    double sx = base_x + (double)sub->current.x * scale;
    double sy = base_y + (double)sub->current.y * scale;
    draw_surface_tree(pass, sub->surface, sx, sy, scale, drawn, ndrawn);
  }
}

struct wlr_surface *xwm_focus_surface(struct server *server) {
  struct xwm *xwm = server->xwm;
  if (xwm == NULL)
    return NULL;
  struct wlr_xwayland_surface *focus = xwm_focus_window(xwm);
  if (focus != NULL && focus->surface != NULL)
    return focus->surface;
  return NULL;
}

void xwm_game_size(struct server *server, int *width, int *height) {
  *width = 0;
  *height = 0;
  struct xwm *xwm = server->xwm;
  if (xwm == NULL)
    return;

  struct wlr_xwayland_surface *focus = xwm_focus_window(xwm);
  if (focus == NULL || focus->surface == NULL || !focus->surface->mapped)
    focus = pick_focus(xwm);
  if (focus == NULL)
    return;

  int w = 0;
  int h = 0;
  if (focus->surface != NULL && wlr_surface_has_buffer(focus->surface)) {
    struct wlr_fbox src;
    wlr_surface_get_buffer_source_box(focus->surface, &src);
    w = (int)src.width;
    h = (int)src.height;
  }
  if (w <= 0 || h <= 0) {
    w = (int)focus->width;
    h = (int)focus->height;
  }
  if (w <= 0 || h <= 0) {
    w = server->ds != NULL && server->ds->host_width > 0
            ? server->ds->host_width
            : DEFAULT_WIDTH;
    h = server->ds != NULL && server->ds->host_height > 0
            ? server->ds->host_height
            : DEFAULT_HEIGHT;
  }
  *width = w;
  *height = h;
}

void xwm_surface_activate(struct server *server, struct wlr_surface *surface) {
  struct xwm *xwm = server->xwm;
  if (xwm == NULL || surface == NULL || !surface->mapped)
    return;

  struct wlr_surface *root_surface = wlr_surface_get_root_surface(surface);
  struct wlr_xwayland_surface *xs = wlr_xwayland_surface_try_from_wlr_surface(
      root_surface != NULL ? root_surface : surface);
  if (xs == NULL || xs->override_redirect || xs->surface == NULL ||
      !xs->surface->mapped)
    return;

  struct xwindow *win = xwindow_find(xwm, xs);
  if (win == NULL || !xwindow_can_focus(xwm, win))
    return;

  win->sequence = ++xwm->next_sequence;
  xwindow_raise(xwm, win);
  if (xwm->windows.next != xwm->windows.prev)
    wlr_xwayland_surface_restack(xs, NULL, XCB_STACK_MODE_ABOVE);
  claim_focus(xwm, xs);
}

int xwm_close_windows(struct server *server) {
  struct xwm *xwm = server->xwm;
  if (xwm == NULL)
    return 0;

  xwm->closing = true;
  int count = 0;
  struct xwindow *win;
  wl_list_for_each(win, &xwm->windows, link) {
    struct wlr_xwayland_surface *xs = win->xs;
    if (xs->override_redirect || xs->surface == NULL || !xs->surface->mapped ||
        xwindow_is_ignored(xwm, win))
      continue;
    wlr_xwayland_surface_close(xs);
    count++;
  }
  return count;
}

void xwm_pick_surface(struct server *server, double host_x, double host_y,
                      struct wlr_surface **surface, double *out_x,
                      double *out_y) {
  struct xwm *xwm = server->xwm;
  *surface = NULL;
  *out_x = 0;
  *out_y = 0;
  if (xwm == NULL)
    return;

  struct fit *fit = &server->fit;
  if (fit->scale <= 0.0 || fit->w <= 0 || fit->h <= 0)
    return;

  struct wlr_xwayland_surface *focus = xwm_focus_window(xwm);
  if (focus == NULL || focus->surface == NULL || !focus->surface->mapped)
    focus = pick_focus(xwm);
  if (focus == NULL || focus->surface == NULL || !focus->surface->mapped)
    return;

  struct xwindow *win;
  wl_list_for_each_reverse(win, &xwm->windows, link) {
    struct wlr_xwayland_surface *xs = win->xs;
    if (!xs->override_redirect || xs->surface == NULL || !xs->surface->mapped ||
        xwindow_is_ignored(xwm, win))
      continue;
    double rx = (double)(xs->x - focus->x);
    double ry = (double)(xs->y - focus->y);
    double dst_x = fit->x + rx * fit->scale;
    double dst_y = fit->y + ry * fit->scale;
    double pw =
        xs->width > 0 ? (double)xs->width : (double)xs->surface->current.width;
    double ph = xs->height > 0 ? (double)xs->height
                               : (double)xs->surface->current.height;
    double dst_w = pw * fit->scale;
    double dst_h = ph * fit->scale;
    if (host_x >= dst_x && host_y >= dst_y && host_x < dst_x + dst_w &&
        host_y < dst_y + dst_h) {
      double local_x = (host_x - dst_x) / fit->scale;
      double local_y = (host_y - dst_y) / fit->scale;
      struct wlr_surface *sub =
          wlr_surface_surface_at(xs->surface, local_x, local_y, out_x, out_y);
      *surface = sub != NULL ? sub : xs->surface;
      if (sub == NULL) {
        *out_x = local_x;
        *out_y = local_y;
      }
      return;
    }
  }

  double gx = (host_x - fit->x) / fit->scale;
  double gy = (host_y - fit->y) / fit->scale;

  int gw = 0;
  int gh = 0;
  xwm_game_size(server, &gw, &gh);
  if (gw > 0 && gh > 0) {
    if (gx < 0.0)
      gx = 0.0;
    if (gy < 0.0)
      gy = 0.0;
    if (gx >= (double)gw)
      gx = (double)gw - 0.01;
    if (gy >= (double)gh)
      gy = (double)gh - 0.01;
  }

  struct wlr_surface *sub =
      wlr_surface_surface_at(focus->surface, gx, gy, out_x, out_y);
  *surface = sub != NULL ? sub : focus->surface;
  if (sub == NULL) {
    *out_x = gx;
    *out_y = gy;
  }
}

static xcb_atom_t intern_atom(xcb_connection_t *conn, const char *name) {
  xcb_intern_atom_cookie_t cookie =
      xcb_intern_atom(conn, 0, (uint16_t)strlen(name), name);
  xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(conn, cookie, NULL);
  if (reply == NULL)
    return XCB_ATOM_NONE;
  xcb_atom_t atom = reply->atom;
  free(reply);
  return atom;
}

static void xwm_dock_tray_icon(struct xwm *xwm, xcb_window_t icon_win,
                               xcb_timestamp_t timestamp) {
  xcb_connection_t *conn = xwm_xcb_conn(xwm);
  if (conn == NULL || xwm->tray_window == XCB_WINDOW_NONE ||
      icon_win == XCB_WINDOW_NONE)
    return;

  dynscope_log_debug("dynscope: docking tray icon 0x%x into hidden tray\n",
                     icon_win);

  struct xwindow *win = xwindow_find_by_id(xwm, icon_win);
  if (win != NULL) {
    win->is_tray = true;
    xwm_drop_focus_if_current(xwm, win->xs);
  }

  xcb_unmap_window(conn, icon_win);
  xcb_reparent_window(conn, icon_win, xwm->tray_window, 0, 0);

  if (xwm->atom_xembed != XCB_ATOM_NONE) {
    xcb_client_message_event_t msg = {
        .response_type = XCB_CLIENT_MESSAGE,
        .format = 32,
        .window = icon_win,
        .type = xwm->atom_xembed,
        .data.data32 =
            {
                timestamp,
                XEMBED_EMBEDDED_NOTIFY,
                0,
                xwm->tray_window,
                XEMBED_VERSION,
            },
    };
    xcb_send_event(conn, 0, icon_win, XCB_EVENT_MASK_NO_EVENT,
                   (const char *)&msg);
  }
  xcb_flush(conn);
}

static bool xwm_user_event_handler(struct wlr_xwayland *xwayland,
                                   xcb_generic_event_t *event) {
  struct xwm *xwm = xwayland->data;
  if (xwm == NULL)
    return false;

  uint8_t type = event->response_type & 0x7f;
  if (type == XCB_CREATE_NOTIFY) {
    xcb_create_notify_event_t *ev = (xcb_create_notify_event_t *)event;
    if (ev->window == xwm->tray_window)
      return true;
  } else if (type == XCB_DESTROY_NOTIFY) {
    xcb_destroy_notify_event_t *ev = (xcb_destroy_notify_event_t *)event;
    if (ev->window == xwm->tray_window)
      return true;
  } else if (type == XCB_CLIENT_MESSAGE) {
    xcb_client_message_event_t *cm = (xcb_client_message_event_t *)event;
    if (cm->window == xwm->tray_window && cm->type == xwm->atom_tray_opcode &&
        cm->format == 32 && cm->data.data32[1] == SYSTEM_TRAY_REQUEST_DOCK) {
      xwm_dock_tray_icon(xwm, cm->data.data32[2], cm->data.data32[0]);
      return true;
    }
  }
  return false;
}

void xwm_xwayland_ready(struct server *server) {
  struct xwm *xwm = server->xwm;
  if (xwm == NULL || server->xwayland == NULL)
    return;

  xcb_connection_t *conn = xwm_xcb_conn(xwm);
  if (conn == NULL)
    return;
  xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
  if (screen == NULL)
    return;

  xwm->atom_tray_selection = intern_atom(conn, "_NET_SYSTEM_TRAY_S0");
  xwm->atom_tray_opcode = intern_atom(conn, "_NET_SYSTEM_TRAY_OPCODE");
  xwm->atom_tray_orientation =
      intern_atom(conn, "_NET_SYSTEM_TRAY_ORIENTATION");
  xwm->atom_tray_visual = intern_atom(conn, "_NET_SYSTEM_TRAY_VISUAL");
  xwm->atom_xembed = intern_atom(conn, "_XEMBED");
  xwm->atom_xembed_info = intern_atom(conn, "_XEMBED_INFO");
  xwm->atom_manager = intern_atom(conn, "MANAGER");

  if (xwm->atom_tray_selection == XCB_ATOM_NONE)
    return;

  xwm->tray_window = xcb_generate_id(conn);
  uint32_t values[] = {1};
  xcb_create_window(conn, XCB_COPY_FROM_PARENT, xwm->tray_window, screen->root,
                    0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT,
                    screen->root_visual, XCB_CW_OVERRIDE_REDIRECT, values);

  if (xwm->atom_tray_orientation != XCB_ATOM_NONE) {
    uint32_t orientation = 0;
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, xwm->tray_window,
                        xwm->atom_tray_orientation, XCB_ATOM_CARDINAL, 32, 1,
                        &orientation);
  }
  if (xwm->atom_tray_visual != XCB_ATOM_NONE) {
    xcb_visualid_t visual = screen->root_visual;
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, xwm->tray_window,
                        xwm->atom_tray_visual, XCB_ATOM_VISUALID, 32, 1,
                        &visual);
  }

  xcb_set_selection_owner(conn, xwm->tray_window, xwm->atom_tray_selection,
                          XCB_CURRENT_TIME);

  if (xwm->atom_manager != XCB_ATOM_NONE) {
    xcb_client_message_event_t msg = {
        .response_type = XCB_CLIENT_MESSAGE,
        .format = 32,
        .window = screen->root,
        .type = xwm->atom_manager,
        .data.data32 =
            {
                XCB_CURRENT_TIME,
                xwm->atom_tray_selection,
                xwm->tray_window,
                0,
                0,
            },
    };
    xcb_send_event(conn, 0, screen->root, XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                   (const char *)&msg);
  }

  server->xwayland->data = xwm;
  server->xwayland->user_event_handler = xwm_user_event_handler;
  xcb_flush(conn);
  dynscope_log_debug("dynscope: hidden tray sink 0x%x initialized\n",
                     xwm->tray_window);
}

int xwm_init(struct server *server) {
  struct xwm *xwm = calloc(1, sizeof(*xwm));
  if (xwm == NULL) {
    dynscope_log_printf("dynscope: out of memory\n");
    return -1;
  }
  xwm->server = server;
  wl_list_init(&xwm->windows);
  xwm->new_surface.notify = handle_new_surface;
  wl_signal_add(&server->xwayland->events.new_surface, &xwm->new_surface);
  server->xwm = xwm;
  return 0;
}

void xwm_finish(struct server *server) {
  struct xwm *xwm = server->xwm;
  if (xwm == NULL)
    return;
  xcb_connection_t *conn = xwm_xcb_conn(xwm);
  if (conn != NULL && xwm->tray_window != XCB_WINDOW_NONE) {
    xcb_destroy_window(conn, xwm->tray_window);
    xcb_flush(conn);
    xwm->tray_window = XCB_WINDOW_NONE;
  }
  server->xwm = NULL;
  if (server->xwayland != NULL) {
    if (server->xwayland->data == xwm) {
      server->xwayland->user_event_handler = NULL;
      server->xwayland->data = NULL;
    }
  }
  wl_list_remove(&xwm->new_surface.link);
  struct xwindow *win;
  struct xwindow *tmp;
  wl_list_for_each_safe(win, tmp, &xwm->windows, link) { xwindow_remove(win); }
  free(xwm);
}

void xwm_draw(struct server *server, struct wlr_render_pass *pass, int width,
              int height) {
  (void)width;
  (void)height;
  struct xwm *xwm = server->xwm;
  if (xwm == NULL)
    return;

  struct fit *fit = &server->fit;
  if (fit->scale <= 0.0 || fit->w <= 0 || fit->h <= 0)
    return;

  struct wlr_xwayland_surface *focus = xwm_focus_window(xwm);
  if (focus == NULL || focus->surface == NULL || !focus->surface->mapped)
    focus = pick_focus(xwm);
  if (focus == NULL || focus->surface == NULL || !focus->surface->mapped)
    return;

  static struct wlr_xwayland_surface *last_logged_focus = NULL;
  static int last_fit_w = 0;
  static int last_fit_h = 0;
  if (focus != last_logged_focus || fit->w != last_fit_w ||
      fit->h != last_fit_h) {
    last_logged_focus = focus;
    last_fit_w = fit->w;
    last_fit_h = fit->h;
    dynscope_log_debug("dynscope: render active %p \"%s\" %ux%u fit at (%.1f, "
                       "%.1f) %dx%d scale %.3f\n",
                       (void *)focus, focus->title != NULL ? focus->title : "",
                       focus->width, focus->height, fit->x, fit->y, fit->w,
                       fit->h, fit->scale);
  }

  struct wlr_surface *drawn[MAX_DRAWN_SURFACES];
  int ndrawn = 0;

  draw_surface_tree(pass, focus->surface, fit->x, fit->y, fit->scale, drawn,
                    &ndrawn);

  struct xwindow *win;
  wl_list_for_each(win, &xwm->windows, link) {
    struct wlr_xwayland_surface *xs = win->xs;
    if (!xs->override_redirect || xs->surface == NULL || !xs->surface->mapped ||
        xwindow_is_ignored(xwm, win))
      continue;
    double rx = (double)(xs->x - focus->x);
    double ry = (double)(xs->y - focus->y);
    double dst_x = fit->x + rx * fit->scale;
    double dst_y = fit->y + ry * fit->scale;
    draw_surface_tree(pass, xs->surface, dst_x, dst_y, fit->scale, drawn,
                      &ndrawn);
  }

  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  for (int i = 0; i < ndrawn; i++)
    wlr_surface_send_frame_done(drawn[i], &now);
}
