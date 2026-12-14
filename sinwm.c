#include <xcb/xcb.h>
#include <xcb/randr.h>
#include <xcb/xinput.h>
#include <xcb/xfixes.h>
#include <xcb/dpms.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <png.h>

#define MAX_CLIENTS 128
#define MAX_MONITORS 32
#define MAX_PORTS 4
#define NAME_LEN 64

#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } while (0)

enum {
  NET_SUPPORTING_WM_CHECK,
  NET_WM_STATE,
  NET_WM_STATE_ABOVE,
  NET_WM_STATE_FULLSCREEN,
  NET_ACTIVE_WINDOW,
  NET_CLIENT_LIST,
  NET_CLOSE_WINDOW,
  NET_WM_NAME,
  NET_WM_WINDOW_TYPE,
  NET_WM_WINDOW_TYPE_DOCK,
  NET_WM_WINDOW_TYPE_SPLASH,
  NET_WM_FULLSCREEN_MONITORS,
  NET_SUPPORTED,
  UTF8_STRING,
  WM_NAME,
  WM_CLASS,
  WM_STATE,
  WM_PROTOCOLS,
  WM_DELETE_WINDOW,
  XROOTPMAP_ID,
  ESETROOT_PMAP_ID,
  SINWM_RESTORE_GEOMETRY,
  COORDINATE_TRANSFORMATION_MATRIX,
  FLOAT,
  ATOM_COUNT
};

static const char *atom_names[ATOM_COUNT] = {
  "_NET_SUPPORTING_WM_CHECK",
  "_NET_WM_STATE",
  "_NET_WM_STATE_ABOVE",
  "_NET_WM_STATE_FULLSCREEN",
  "_NET_ACTIVE_WINDOW",
  "_NET_CLIENT_LIST",
  "_NET_CLOSE_WINDOW",
  "_NET_WM_NAME",
  "_NET_WM_WINDOW_TYPE",
  "_NET_WM_WINDOW_TYPE_DOCK",
  "_NET_WM_WINDOW_TYPE_SPLASH",
  "_NET_WM_FULLSCREEN_MONITORS",
  "_NET_SUPPORTED",
  "UTF8_STRING",
  "WM_NAME",
  "WM_CLASS",
  "WM_STATE",
  "WM_PROTOCOLS",
  "WM_DELETE_WINDOW",
  "_XROOTPMAP_ID",
  "ESETROOT_PMAP_ID",
  "_SINWM_RESTORE_GEOMETRY",
  "Coordinate Transformation Matrix",
  "FLOAT"
};

typedef struct {
  char ports[MAX_PORTS][NAME_LEN];
  int port_count;
  xcb_randr_crtc_t crtc;
  int automatic;
  int x;
  int y;
  int width;
  int height;
  int rotation;
  int primary;
} monitor_t;

typedef struct {
  xcb_window_t window;
  int mapped;
  int dock;
  int splash;
  int above;
  int fullscreen;
  int span_all;
  int has_monitors;
  int32_t monitor_refs[4];
  char monitor_ports[4][NAME_LEN];
  xcb_rectangle_t restore;
  unsigned focus_order;
} client_t;

static xcb_connection_t *conn;
static xcb_screen_t *screen;
static xcb_window_t root;
static xcb_atom_t atoms[ATOM_COUNT];
static xcb_window_t support_window = XCB_WINDOW_NONE;
static uint8_t randr_event_base;
static uint8_t xinput_opcode;
static int has_xi2 = 0;

static client_t clients[MAX_CLIENTS];
static int client_count = 0;
static unsigned focus_counter = 0;
static xcb_window_t active_window = XCB_WINDOW_NONE;

static monitor_t monitors[MAX_MONITORS];
static int monitor_count = 0;
static monitor_t previous_monitors[MAX_MONITORS];
static int previous_monitor_count = -1;
static int desktop_width = 0, desktop_height = 0;

static uint8_t *wallpaper_pixels = NULL;
static xcb_pixmap_t root_pixmap = XCB_PIXMAP_NONE;
static int wallpaper_width = 0, wallpaper_height = 0;
static char wallpaper_path[1024];
static char wallpaper_dir[1024];
static const char *wallpaper_file = NULL;
static int wallpaper_fd = -1;
static long long pack_at = -1;
static monitor_t settled[MAX_MONITORS];
static int settled_count = 0;

static const float m0[9]   = {  1,  0, 0,   0,  1, 0,  0, 0, 1 };
static const float m90[9]  = {  0, -1, 1,   1,  0, 0,  0, 0, 1 };
static const float m180[9] = { -1,  0, 1,   0, -1, 1,  0, 0, 1 };
static const float m270[9] = {  0,  1, 0,  -1,  0, 1,  0, 0, 1 };

static xcb_get_property_reply_t *get_property(xcb_window_t w, xcb_atom_t property, xcb_atom_t type, uint32_t length) {
  return xcb_get_property_reply(conn, xcb_get_property(conn, 0, w, property, type, 0, length), NULL);
}

static int has_atom(xcb_window_t w, xcb_atom_t property, xcb_atom_t value) {
  xcb_get_property_reply_t *r = get_property(w, property, XCB_ATOM_ATOM, 64);
  if (!r)
    return 0;

  int found = 0;
  if (r->format == 32) {
    xcb_atom_t *list = xcb_get_property_value(r);
    for (uint32_t i = 0; i < r->value_len && !found; i++)
      found = list[i] == value;
  }
  free(r);
  return found;
}

static void set_state_atom(xcb_window_t w, xcb_atom_t value, int on) {
  xcb_get_property_reply_t *r = get_property(w, atoms[NET_WM_STATE], XCB_ATOM_ATOM, 32);
  xcb_atom_t list[33];
  uint32_t n = 0;
  int present = 0;

  if (r && r->format == 32) {
    xcb_atom_t *current = xcb_get_property_value(r);
    for (uint32_t i = 0; i < r->value_len && i < 32; i++) {
      if (current[i] == value)
        present = 1;
      else
        list[n++] = current[i];
    }
  }
  free(r);

  if (present == on)
    return;
  if (on)
    list[n++] = value;

  if (n == 0)
    xcb_delete_property(conn, w, atoms[NET_WM_STATE]);
  else
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, w, atoms[NET_WM_STATE], XCB_ATOM_ATOM, 32, n, list);
}

static xcb_get_geometry_reply_t *get_geometry(xcb_window_t w) {
  return xcb_get_geometry_reply(conn, xcb_get_geometry(conn, w), NULL);
}

static int is_viewable(xcb_window_t w) {
  xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(conn, xcb_get_window_attributes(conn, w), NULL);
  if (!a)
    return 0;
  int viewable = a->map_state == XCB_MAP_STATE_VIEWABLE && !a->override_redirect;
  free(a);
  return viewable;
}

static void send_configure_notify(xcb_window_t w, int x, int y, int width, int height, int border) {
  xcb_configure_notify_event_t ev;
  memset(&ev, 0, sizeof(ev));
  ev.response_type = XCB_CONFIGURE_NOTIFY;
  ev.event = w;
  ev.window = w;
  ev.above_sibling = XCB_WINDOW_NONE;
  ev.x = x;
  ev.y = y;
  ev.width = width;
  ev.height = height;
  ev.border_width = border;
  xcb_send_event(conn, 0, w, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&ev);
}

static void move_resize(xcb_window_t w, int x, int y, int width, int height) {
  xcb_get_geometry_reply_t *g = get_geometry(w);
  if (!g)
    return;

  if (g->x != x || g->y != y || g->width != width || g->height != height) {
    uint32_t values[] = { (uint32_t)x, (uint32_t)y, (uint32_t)width, (uint32_t)height };
    xcb_configure_window(conn, w, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, values);
    send_configure_notify(w, x, y, width, height, g->border_width);
  }
  free(g);
}

static void raise_window(xcb_window_t w) {
  uint32_t mode = XCB_STACK_MODE_ABOVE;
  xcb_configure_window(conn, w, XCB_CONFIG_WINDOW_STACK_MODE, &mode);
}

static client_t *find_client(xcb_window_t w) {
  for (int i = 0; i < client_count; i++)
    if (clients[i].window == w)
      return &clients[i];
  return NULL;
}

static client_t *create_client(xcb_window_t w) {
  if (client_count >= MAX_CLIENTS) {
    LOG("Too many windows, not managing 0x%08x", w);
    return NULL;
  }
  client_t *c = &clients[client_count++];
  memset(c, 0, sizeof(*c));
  c->window = w;
  for (int i = 0; i < 4; i++)
    c->monitor_refs[i] = -1;
  return c;
}

static void remove_client(client_t *c) {
  int i = c - clients;
  memmove(&clients[i], &clients[i + 1], (size_t)(client_count - i - 1) * sizeof(clients[0]));
  client_count--;
}

static void restack(void) {
  for (int i = 0; i < client_count; i++)
    if (clients[i].mapped && (clients[i].dock || clients[i].above))
      raise_window(clients[i].window);
}

static void update_client_list(void) {
  xcb_window_t list[MAX_CLIENTS];
  int n = 0;
  for (int i = 0; i < client_count; i++)
    if (clients[i].mapped)
      list[n++] = clients[i].window;
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root, atoms[NET_CLIENT_LIST], XCB_ATOM_WINDOW, 32, n, list);
}

static void set_wm_state(xcb_window_t w, uint32_t state) {
  uint32_t data[] = { state, XCB_WINDOW_NONE };
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, w, atoms[WM_STATE], atoms[WM_STATE], 32, 2, data);
}

static void set_active(xcb_window_t w) {
  active_window = w;
  if (w == XCB_WINDOW_NONE)
    xcb_delete_property(conn, root, atoms[NET_ACTIVE_WINDOW]);
  else
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root, atoms[NET_ACTIVE_WINDOW], XCB_ATOM_WINDOW, 32, 1, &w);
}

static int focusable(client_t *c) {
  return c->mapped && !c->dock && !c->splash;
}

static void focus_client(client_t *c, xcb_timestamp_t time) {
  xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT, c->window, time ? time : XCB_CURRENT_TIME);
  c->focus_order = ++focus_counter;
  set_active(c->window);
}

static void focus_next(void) {
  client_t *best = NULL;
  for (int i = 0; i < client_count; i++)
    if (focusable(&clients[i]) && clients[i].focus_order && (!best || clients[i].focus_order > best->focus_order))
      best = &clients[i];

  if (best) {
    focus_client(best, 0);
  } else {
    xcb_set_input_focus(conn, XCB_INPUT_FOCUS_POINTER_ROOT, root, XCB_CURRENT_TIME);
    set_active(XCB_WINDOW_NONE);
  }
}

static int monitor_has_port(const monitor_t *m, const char *port) {
  for (int i = 0; i < m->port_count; i++)
    if (strcmp(m->ports[i], port) == 0)
      return 1;
  return 0;
}

static monitor_t *monitor_by_port(const char *port) {
  for (int i = 0; i < monitor_count; i++)
    if (monitor_has_port(&monitors[i], port))
      return &monitors[i];
  return NULL;
}

static monitor_t *monitor_by_index(int index) {
  return (index >= 0 && index < monitor_count) ? &monitors[index] : NULL;
}

static monitor_t *primary_monitor(void) {
  monitor_t *leftmost = NULL;
  for (int i = 0; i < monitor_count; i++) {
    if (monitors[i].primary)
      return &monitors[i];
    if (!leftmost || monitors[i].x < leftmost->x || (monitors[i].x == leftmost->x && monitors[i].y < leftmost->y))
      leftmost = &monitors[i];
  }
  return leftmost;
}

static monitor_t *monitor_for_rect(int x, int y, int width, int height) {
  monitor_t *best = NULL;
  long best_area = 0;
  for (int i = 0; i < monitor_count; i++) {
    monitor_t *m = &monitors[i];
    int x1 = m->x > x ? m->x : x;
    int y1 = m->y > y ? m->y : y;
    int x2 = m->x + m->width < x + width ? m->x + m->width : x + width;
    int y2 = m->y + m->height < y + height ? m->y + m->height : y + height;
    long area = (x2 > x1 && y2 > y1) ? (long)(x2 - x1) * (y2 - y1) : 0;
    if (area > best_area) {
      best_area = area;
      best = m;
    }
  }
  return best;
}

static void read_port_name(xcb_randr_output_t output, char name[NAME_LEN], int *rotation, xcb_randr_crtc_t *crtc_id) {
  name[0] = '\0';
  xcb_randr_get_output_info_reply_t *info = xcb_randr_get_output_info_reply(conn, xcb_randr_get_output_info(conn, output, XCB_CURRENT_TIME), NULL);
  if (!info)
    return;

  int len = xcb_randr_get_output_info_name_length(info);
  if (len >= NAME_LEN)
    len = NAME_LEN - 1;
  memcpy(name, xcb_randr_get_output_info_name(info), len);
  name[len] = '\0';

  if (crtc_id)
    *crtc_id = info->crtc;
  if (rotation && info->crtc != XCB_NONE) {
    xcb_randr_get_crtc_info_reply_t *crtc = xcb_randr_get_crtc_info_reply(conn, xcb_randr_get_crtc_info(conn, info->crtc, XCB_CURRENT_TIME), NULL);
    if (crtc) {
      *rotation = crtc->rotation & 0x0f;
      free(crtc);
    }
  }
  free(info);
}

static void read_atom_name(xcb_atom_t atom, char name[NAME_LEN]) {
  name[0] = '\0';
  xcb_get_atom_name_reply_t *r = xcb_get_atom_name_reply(conn, xcb_get_atom_name(conn, atom), NULL);
  if (!r)
    return;
  int len = xcb_get_atom_name_name_length(r);
  if (len >= NAME_LEN)
    len = NAME_LEN - 1;
  memcpy(name, xcb_get_atom_name_name(r), len);
  name[len] = '\0';
  free(r);
}

static void query_monitors(void) {
  xcb_randr_get_monitors_reply_t *r = xcb_randr_get_monitors_reply(conn, xcb_randr_get_monitors(conn, root, 1), NULL);
  if (!r) {
    LOG("Failed to get RandR monitors");
    return;
  }

  monitor_t found[MAX_MONITORS];
  int n = 0;

  xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(r);
  for (; it.rem && n < MAX_MONITORS; xcb_randr_monitor_info_next(&it)) {
    xcb_randr_monitor_info_t *info = it.data;
    if (info->width == 0 || info->height == 0)
      continue;

    monitor_t *m = &found[n++];
    memset(m, 0, sizeof(*m));
    m->x = info->x;
    m->y = info->y;
    m->width = info->width;
    m->height = info->height;
    m->primary = info->primary;
    m->automatic = info->automatic;
    m->rotation = XCB_RANDR_ROTATION_ROTATE_0;

    xcb_randr_output_t *outputs = xcb_randr_monitor_info_outputs(info);
    int count = xcb_randr_monitor_info_outputs_length(info);
    for (int i = 0; i < count && m->port_count < MAX_PORTS; i++) {
      read_port_name(outputs[i], m->ports[m->port_count], i == 0 ? &m->rotation : NULL, i == 0 ? &m->crtc : NULL);
      if (m->ports[m->port_count][0])
        m->port_count++;
    }
    if (m->port_count == 0) {
      read_atom_name(info->name, m->ports[0]);
      m->port_count = 1;
    }
  }
  free(r);

  if (n == 0) {
    if (monitor_count > 0)
      LOG("No active monitors reported; keeping previous layout (%d monitors)", monitor_count);
    return;
  }

  memcpy(monitors, found, (size_t)n * sizeof(found[0]));
  monitor_count = n;
  desktop_width = 0;
  desktop_height = 0;
  for (int i = 0; i < n; i++) {
    if (monitors[i].x + monitors[i].width > desktop_width)
      desktop_width = monitors[i].x + monitors[i].width;
    if (monitors[i].y + monitors[i].height > desktop_height)
      desktop_height = monitors[i].y + monitors[i].height;
  }
}

static int layout_changed(void) {
  return monitor_count != previous_monitor_count || memcmp(monitors, previous_monitors, (size_t)monitor_count * sizeof(monitors[0])) != 0;
}

static void log_layout(void) {
  char line[1024];
  int len = snprintf(line, sizeof(line), "Monitors (%dx%d):", desktop_width, desktop_height);
  for (int i = 0; i < monitor_count && len < (int)sizeof(line); i++)
    len += snprintf(line + len, sizeof(line) - len, " [%d] %s %dx%d+%d+%d%s", i, monitors[i].ports[0], monitors[i].width, monitors[i].height, monitors[i].x, monitors[i].y, monitors[i].primary ? " primary" : "");
  LOG("%s", line);
}

static void move_crtc(xcb_randr_crtc_t crtc, int x, xcb_timestamp_t config_time) {
  xcb_randr_get_crtc_info_reply_t *info = xcb_randr_get_crtc_info_reply(conn, xcb_randr_get_crtc_info(conn, crtc, config_time), NULL);
  if (!info)
    return;

  xcb_randr_set_crtc_config_reply_t *r = xcb_randr_set_crtc_config_reply(conn,
    xcb_randr_set_crtc_config(conn, crtc, XCB_CURRENT_TIME, config_time, x, 0, info->mode, info->rotation,
                              xcb_randr_get_crtc_info_outputs_length(info), xcb_randr_get_crtc_info_outputs(info)), NULL);
  if (!r || r->status != XCB_RANDR_SET_CONFIG_SUCCESS)
    LOG("Failed to move CRTC %u to x=%d (status %d)", crtc, x, r ? r->status : -1);
  free(r);
  free(info);
}

static void remember_settled_layout(void) {
  memcpy(settled, monitors, sizeof(monitors));
  settled_count = monitor_count;
}

static int only_sizes_changed(void) {
  if (monitor_count != settled_count)
    return 0;

  int resized = 0;
  for (int i = 0; i < monitor_count; i++) {
    monitor_t *before = NULL;
    for (int j = 0; j < settled_count && !before; j++)
      if (strcmp(settled[j].ports[0], monitors[i].ports[0]) == 0)
        before = &settled[j];
    if (!before || before->x != monitors[i].x || before->y != monitors[i].y)
      return 0;
    if (before->width != monitors[i].width || before->height != monitors[i].height)
      resized = 1;
  }
  return resized;
}

static void pack_monitors(void) {
  if (monitor_count < 2)
    return;

  monitor_t *row[MAX_MONITORS];
  for (int i = 0; i < monitor_count; i++) {
    if (!monitors[i].automatic || monitors[i].crtc == XCB_NONE || monitors[i].y != 0)
      return;
    int j = i;
    while (j > 0 && row[j - 1]->x > monitors[i].x) {
      row[j] = row[j - 1];
      j--;
    }
    row[j] = &monitors[i];
  }

  int x = 0, height = 0, gaps = 0;
  for (int i = 0; i < monitor_count; i++) {
    if (i > 0 && row[i]->x < row[i - 1]->x + row[i - 1]->width)
      return;
    if (row[i]->x != x)
      gaps = 1;
    x += row[i]->width;
    if (row[i]->height > height)
      height = row[i]->height;
  }
  if (!gaps)
    return;

  xcb_randr_get_screen_resources_current_reply_t *res = xcb_randr_get_screen_resources_current_reply(conn, xcb_randr_get_screen_resources_current(conn, root), NULL);
  if (!res)
    return;

  LOG("Displays have gaps; laying them out left to right");
  xcb_randr_crtc_t crtcs[MAX_MONITORS];
  int targets[MAX_MONITORS];
  for (int i = 0, left = 0; i < monitor_count; left += row[i]->width, i++) {
    crtcs[i] = row[i]->crtc;
    targets[i] = row[i]->x != left ? left : -1;
  }
  xcb_grab_server(conn);
  for (int i = 0; i < monitor_count; i++)
    if (targets[i] >= 0)
      move_crtc(crtcs[i], targets[i], res->config_timestamp);
  int mm_width = screen->width_in_pixels ? x * screen->width_in_millimeters / screen->width_in_pixels : x * 254 / 960;
  int mm_height = screen->height_in_pixels ? height * screen->height_in_millimeters / screen->height_in_pixels : height * 254 / 960;
  xcb_randr_set_screen_size(conn, root, x, height, mm_width, mm_height);
  xcb_ungrab_server(conn);
  free(res);
}

static void grow(const monitor_t *m, int *found, int *x1, int *y1, int *x2, int *y2) {
  if (!*found || m->x < *x1) *x1 = m->x;
  if (!*found || m->y < *y1) *y1 = m->y;
  if (!*found || m->x + m->width > *x2) *x2 = m->x + m->width;
  if (!*found || m->y + m->height > *y2) *y2 = m->y + m->height;
  *found = 1;
}

static monitor_t *fallback_monitor(client_t *c) {
  monitor_t *m = monitor_for_rect(c->restore.x, c->restore.y, c->restore.width, c->restore.height);
  return m ? m : primary_monitor();
}

static int fullscreen_rect(client_t *c, int *x, int *y, int *width, int *height) {
  if (monitor_count == 0)
    return -1;

  int found = 0, x1 = 0, y1 = 0, x2 = 0, y2 = 0;

  if (c->span_all) {
    for (int i = 0; i < monitor_count; i++)
      grow(&monitors[i], &found, &x1, &y1, &x2, &y2);
  } else {
    for (int i = 0; i < 4; i++) {
      monitor_t *m = NULL;
      if (c->monitor_ports[i][0]) {
        m = monitor_by_port(c->monitor_ports[i]);
      } else if (c->has_monitors && (m = monitor_by_index(c->monitor_refs[i]))) {
        memcpy(c->monitor_ports[i], m->ports[0], NAME_LEN);
      }
      if (m)
        grow(m, &found, &x1, &y1, &x2, &y2);
    }

    if (!found && !c->has_monitors && !c->monitor_ports[0][0]) {
      monitor_t *m = fallback_monitor(c);
      for (int i = 0; i < 4; i++)
        memcpy(c->monitor_ports[i], m->ports[0], NAME_LEN);
      grow(m, &found, &x1, &y1, &x2, &y2);
    }

    if (!found)
      grow(fallback_monitor(c), &found, &x1, &y1, &x2, &y2);
  }

  *x = x1;
  *y = y1;
  *width = x2 - x1;
  *height = y2 - y1;
  return 0;
}

static void apply_fullscreen(client_t *c) {
  int x, y, width, height;
  if (fullscreen_rect(c, &x, &y, &width, &height) != 0)
    return;
  move_resize(c->window, x, y, width, height);
  raise_window(c->window);
}

static void set_fullscreen_monitors(client_t *c, const int32_t refs[4]) {
  c->span_all = refs[0] == -1 && refs[1] == -1 && refs[2] == -1 && refs[3] == -1;
  c->has_monitors = !c->span_all;
  memcpy(c->monitor_refs, refs, sizeof(c->monitor_refs));
  memset(c->monitor_ports, 0, sizeof(c->monitor_ports));
}

static void load_fullscreen_monitors(client_t *c) {
  xcb_get_property_reply_t *r = get_property(c->window, atoms[NET_WM_FULLSCREEN_MONITORS], XCB_ATOM_CARDINAL, 4);
  if (r && r->format == 32 && r->value_len == 4) {
    int32_t *refs = xcb_get_property_value(r);
    if ((!c->has_monitors && !c->span_all) || memcmp(refs, c->monitor_refs, sizeof(c->monitor_refs)) != 0)
      set_fullscreen_monitors(c, refs);
  } else if (c->has_monitors || c->span_all) {
    int32_t none[4] = { -1, -1, -1, -1 };
    set_fullscreen_monitors(c, none);
    c->span_all = 0;
    c->has_monitors = 0;
  }
  free(r);
}

static void enter_fullscreen(client_t *c) {
  if (!c->fullscreen) {
    xcb_get_property_reply_t *r = get_property(c->window, atoms[SINWM_RESTORE_GEOMETRY], XCB_ATOM_CARDINAL, 4);
    if (r && r->format == 32 && r->value_len == 4) {
      int32_t *v = xcb_get_property_value(r);
      c->restore = (xcb_rectangle_t){ v[0], v[1], v[2], v[3] };
    } else {
      xcb_get_geometry_reply_t *g = get_geometry(c->window);
      if (!g) {
        free(r);
        return;
      }
      c->restore = (xcb_rectangle_t){ g->x, g->y, g->width, g->height };
      free(g);
      int32_t v[4] = { c->restore.x, c->restore.y, c->restore.width, c->restore.height };
      xcb_change_property(conn, XCB_PROP_MODE_REPLACE, c->window, atoms[SINWM_RESTORE_GEOMETRY], XCB_ATOM_CARDINAL, 32, 4, v);
    }
    free(r);

    if (!c->has_monitors)
      memset(c->monitor_ports, 0, sizeof(c->monitor_ports));
    c->fullscreen = 1;
  }

  set_state_atom(c->window, atoms[NET_WM_STATE_FULLSCREEN], 1);
  apply_fullscreen(c);
  restack();
}

static void leave_fullscreen(client_t *c) {
  set_state_atom(c->window, atoms[NET_WM_STATE_FULLSCREEN], 0);
  if (!c->fullscreen)
    return;

  c->fullscreen = 0;
  if (!c->has_monitors)
    memset(c->monitor_ports, 0, sizeof(c->monitor_ports));
  xcb_delete_property(conn, c->window, atoms[SINWM_RESTORE_GEOMETRY]);
  move_resize(c->window, c->restore.x, c->restore.y, c->restore.width, c->restore.height);
}

static void move_offscreen_windows(void) {
  monitor_t *primary = primary_monitor();
  if (!primary)
    return;

  xcb_query_tree_reply_t *tree = xcb_query_tree_reply(conn, xcb_query_tree(conn, root), NULL);
  if (!tree)
    return;

  xcb_window_t *children = xcb_query_tree_children(tree);
  int len = xcb_query_tree_children_length(tree);

  for (int i = 0; i < len; i++) {
    xcb_window_t w = children[i];
    client_t *c = find_client(w);
    if (w == support_window || (c && (c->fullscreen || c->dock || c->splash)))
      continue;
    if (!c && (has_atom(w, atoms[NET_WM_WINDOW_TYPE], atoms[NET_WM_WINDOW_TYPE_DOCK]) || has_atom(w, atoms[NET_WM_WINDOW_TYPE], atoms[NET_WM_WINDOW_TYPE_SPLASH])))
      continue;

    xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(conn, xcb_get_window_attributes(conn, w), NULL);
    int skip = !a || a->override_redirect;
    free(a);
    if (skip)
      continue;

    xcb_get_geometry_reply_t *g = get_geometry(w);
    if (!g)
      continue;
    if (!monitor_for_rect(g->x, g->y, g->width, g->height)) {
      int width = g->width > primary->width ? primary->width : g->width;
      int height = g->height > primary->height ? primary->height : g->height;
      move_resize(w, primary->x, primary->y, width, height);
    }
    free(g);
  }
  free(tree);
}

static int root_is_32bpp(void) {
  xcb_format_iterator_t it = xcb_setup_pixmap_formats_iterator(xcb_get_setup(conn));
  for (; it.rem; xcb_format_next(&it))
    if (it.data->depth == screen->root_depth)
      return it.data->bits_per_pixel == 32;
  return 0;
}

static int load_wallpaper(const char *path) {
  if (!root_is_32bpp()) {
    LOG("Root depth %d is not stored as 32bpp; wallpaper disabled", screen->root_depth);
    return 0;
  }

  png_image img;
  memset(&img, 0, sizeof(img));
  img.version = PNG_IMAGE_VERSION;
  if (!png_image_begin_read_from_file(&img, path)) {
    if (access(path, F_OK) == 0)
      LOG("Failed to decode wallpaper %s (%s)", path, img.message);
    return 0;
  }

  if (img.width == 0 || img.height == 0 || img.width > 32767 || img.height > 32767) {
    LOG("Wallpaper %s has unsupported size %ux%u", path, img.width, img.height);
    png_image_free(&img);
    return 0;
  }

  int lsb = xcb_get_setup(conn)->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST;
  img.format = lsb ? PNG_FORMAT_BGRA : PNG_FORMAT_ARGB;
  uint8_t *pixels = malloc(PNG_IMAGE_SIZE(img));
  if (!pixels || !png_image_finish_read(&img, NULL, pixels, 0, NULL)) {
    LOG("Failed to decode wallpaper %s (%s)", path, pixels ? img.message : "out of memory");
    free(pixels);
    png_image_free(&img);
    return 0;
  }

  // flatten transparency onto black so scaling doesn't bleed hidden colors
  int width = img.width, height = img.height, a = lsb ? 3 : 0;
  for (size_t i = 0; i < (size_t)width * height; i++) {
    uint8_t *p = pixels + i * 4;
    if (p[a] != 0xFF)
      for (int ch = 0; ch < 4; ch++)
        if (ch != a)
          p[ch] = (uint8_t)((p[ch] * p[a] + 127) / 255);
    p[a] = 0xFF;
  }
  png_image_free(&img);

  free(wallpaper_pixels);
  wallpaper_pixels = pixels;
  wallpaper_width = width;
  wallpaper_height = height;
  return 1;
}

typedef struct {
  int taps;
  int *index;
  float *weight;
} kernel_t;

static void free_kernel(kernel_t *k) {
  free(k->index);
  free(k->weight);
}

// Triangle filter mapping out_len output pixels onto source pixels starting at
// `start` with `scale` output pixels per source pixel. Widens when shrinking so
// downscaling averages instead of skipping pixels.
static int make_kernel(kernel_t *k, int out_len, int in_len, double start, double scale) {
  double support = scale < 1 ? 1 / scale : 1;
  k->taps = (int)(support * 2) + 2;
  k->index = malloc(sizeof(int) * (size_t)out_len * k->taps);
  k->weight = malloc(sizeof(float) * (size_t)out_len * k->taps);
  if (!k->index || !k->weight) {
    free_kernel(k);
    return 0;
  }

  for (int o = 0; o < out_len; o++) {
    double center = start + (o + 0.5) / scale;
    double lo = center - support;
    int first = (int)lo - (lo < (int)lo);
    int *idx = k->index + (size_t)o * k->taps;
    float *w = k->weight + (size_t)o * k->taps;
    float sum = 0;
    for (int t = 0; t < k->taps; t++) {
      int i = first + t;
      double d = (i + 0.5 - center) / support;
      if (d < 0)
        d = -d;
      w[t] = d < 1 ? (float)(1 - d) : 0;
      idx[t] = i < 0 ? 0 : i >= in_len ? in_len - 1 : i;
      sum += w[t];
    }
    for (int t = 0; t < k->taps; t++)
      w[t] /= sum;
  }
  return 1;
}

static uint8_t clamp_byte(float v) {
  return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5f);
}

// Scale the wallpaper to fill dw x dh, cropping the overflow evenly (cover).
static uint8_t *scale_cover(int dw, int dh) {
  int sw = wallpaper_width, sh = wallpaper_height;
  double sx = (double)dw / sw, sy = (double)dh / sh;
  double scale = sx > sy ? sx : sy;
  kernel_t kx = { 0 }, ky = { 0 };
  uint8_t *tmp = NULL, *out = NULL;
  float *acc = NULL;

  if (!make_kernel(&kx, dw, sw, (sw - dw / scale) / 2, scale) ||
      !make_kernel(&ky, dh, sh, (sh - dh / scale) / 2, scale))
    goto done;

  // only the source rows the vertical pass reads get scaled horizontally
  int row_lo = ky.index[0], row_hi = ky.index[(size_t)dh * ky.taps - 1];
  int rows = row_hi - row_lo + 1;
  tmp = malloc((size_t)dw * rows * 4);
  out = malloc((size_t)dw * dh * 4);
  acc = malloc(sizeof(float) * (size_t)dw * 4);
  if (!tmp || !out || !acc) {
    free(out);
    out = NULL;
    goto done;
  }

  for (int y = 0; y < rows; y++) {
    const uint8_t *in = wallpaper_pixels + (size_t)(row_lo + y) * sw * 4;
    uint8_t *line = tmp + (size_t)y * dw * 4;
    for (int x = 0; x < dw; x++) {
      const int *idx = kx.index + (size_t)x * kx.taps;
      const float *w = kx.weight + (size_t)x * kx.taps;
      float c0 = 0, c1 = 0, c2 = 0, c3 = 0;
      for (int t = 0; t < kx.taps; t++) {
        const uint8_t *p = in + (size_t)idx[t] * 4;
        c0 += w[t] * p[0];
        c1 += w[t] * p[1];
        c2 += w[t] * p[2];
        c3 += w[t] * p[3];
      }
      line[x * 4] = clamp_byte(c0);
      line[x * 4 + 1] = clamp_byte(c1);
      line[x * 4 + 2] = clamp_byte(c2);
      line[x * 4 + 3] = clamp_byte(c3);
    }
  }

  for (int y = 0; y < dh; y++) {
    const int *idx = ky.index + (size_t)y * ky.taps;
    const float *w = ky.weight + (size_t)y * ky.taps;
    memset(acc, 0, sizeof(float) * (size_t)dw * 4);
    for (int t = 0; t < ky.taps; t++) {
      if (w[t] == 0)
        continue;
      const uint8_t *line = tmp + (size_t)(idx[t] - row_lo) * dw * 4;
      for (int i = 0; i < dw * 4; i++)
        acc[i] += w[t] * line[i];
    }
    uint8_t *o = out + (size_t)y * dw * 4;
    for (int i = 0; i < dw * 4; i++)
      o[i] = clamp_byte(acc[i]);
  }

done:
  free(acc);
  free(tmp);
  free_kernel(&kx);
  free_kernel(&ky);
  return out;
}

static void put_pixels(xcb_drawable_t d, xcb_gcontext_t gc, int x, int y, int width, int height, const uint8_t *pixels) {
  uint32_t stride = width * 4;
  uint32_t max_bytes = xcb_get_maximum_request_length(conn) * 4;
  int rows = max_bytes > 64 + stride ? (int)((max_bytes - 64) / stride) : 1;
  for (int row = 0; row < height; row += rows) {
    int n = height - row < rows ? height - row : rows;
    xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, d, gc, width, n, x, y + row, 0, screen->root_depth, n * stride, pixels + (size_t)row * stride);
  }
}

static void draw_wallpaper(void) {
  if (monitor_count == 0 || desktop_width <= 0 || desktop_height <= 0)
    return;

  if (!wallpaper_pixels) {
    xcb_change_window_attributes(conn, root, XCB_CW_BACK_PIXEL, &screen->black_pixel);
    xcb_clear_area(conn, 0, root, 0, 0, 0, 0);
    return;
  }

  xcb_pixmap_t background = xcb_generate_id(conn);
  xcb_create_pixmap(conn, screen->root_depth, background, root, desktop_width, desktop_height);
  xcb_gcontext_t gc = xcb_generate_id(conn);
  xcb_create_gc(conn, gc, background, XCB_GC_FOREGROUND, &screen->black_pixel);
  xcb_poly_fill_rectangle(conn, background, gc, 1, &(xcb_rectangle_t){ 0, 0, desktop_width, desktop_height });

  for (int i = 0; i < monitor_count; i++) {
    monitor_t *m = &monitors[i];
    uint8_t *scaled = scale_cover(m->width, m->height);
    if (!scaled) {
      LOG("Out of memory scaling wallpaper for %s", m->ports[0]);
      continue;
    }
    put_pixels(background, gc, m->x, m->y, m->width, m->height, scaled);
    free(scaled);
  }
  xcb_free_gc(conn, gc);

  xcb_change_window_attributes(conn, root, XCB_CW_BACK_PIXMAP, &background);
  xcb_clear_area(conn, 0, root, 0, 0, 0, 0);
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root, atoms[XROOTPMAP_ID], XCB_ATOM_PIXMAP, 32, 1, &background);
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root, atoms[ESETROOT_PMAP_ID], XCB_ATOM_PIXMAP, 32, 1, &background);
  if (root_pixmap != XCB_PIXMAP_NONE)
    xcb_free_pixmap(conn, root_pixmap);
  root_pixmap = background;
}

static void set_touch_matrix(xcb_input_device_id_t device, const monitor_t *m) {
  const float *r = m->rotation == XCB_RANDR_ROTATION_ROTATE_90  ? m90
                 : m->rotation == XCB_RANDR_ROTATION_ROTATE_180 ? m180
                 : m->rotation == XCB_RANDR_ROTATION_ROTATE_270 ? m270
                 : m0;
  const float fit[9] = {
    (float)m->width / desktop_width, 0, (float)m->x / desktop_width,
    0, (float)m->height / desktop_height, (float)m->y / desktop_height,
    0, 0, 1
  };
  float matrix[9];
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 3; j++)
      matrix[i * 3 + j] = fit[i * 3] * r[j] + fit[i * 3 + 1] * r[3 + j] + fit[i * 3 + 2] * r[6 + j];

  xcb_input_xi_change_property(conn, device, XCB_PROP_MODE_REPLACE, 32, atoms[COORDINATE_TRANSFORMATION_MATRIX], atoms[FLOAT], 9, matrix);
}

static void update_touch_devices(void) {
  monitor_t *target = primary_monitor();
  if (!has_xi2 || !target || desktop_width <= 0 || desktop_height <= 0)
    return;

  xcb_input_xi_query_device_reply_t *r = xcb_input_xi_query_device_reply(conn, xcb_input_xi_query_device(conn, XCB_INPUT_DEVICE_ALL), NULL);
  if (!r)
    return;

  xcb_input_xi_device_info_iterator_t it = xcb_input_xi_query_device_infos_iterator(r);
  for (; it.rem; xcb_input_xi_device_info_next(&it)) {
    if (it.data->type != XCB_INPUT_DEVICE_TYPE_SLAVE_POINTER)
      continue;
    xcb_input_device_class_iterator_t ci = xcb_input_xi_device_info_classes_iterator(it.data);
    for (; ci.rem; xcb_input_device_class_next(&ci)) {
      if (ci.data->type == XCB_INPUT_DEVICE_CLASS_TYPE_TOUCH && ((xcb_input_touch_class_t *)ci.data)->mode == XCB_INPUT_TOUCH_MODE_DIRECT) {
        set_touch_matrix(it.data->deviceid, target);
        break;
      }
    }
  }
  free(r);
}

static void apply_layout(void) {
  log_layout();
  move_offscreen_windows();
  for (int i = 0; i < client_count; i++)
    if (clients[i].fullscreen)
      apply_fullscreen(&clients[i]);
  restack();
  draw_wallpaper();
  update_touch_devices();
  memcpy(previous_monitors, monitors, sizeof(monitors));
  previous_monitor_count = monitor_count;
}

static void set_default_names(xcb_window_t w) {
  const char *unnamed = "Unnamed";
  xcb_get_property_reply_t *r = get_property(w, atoms[WM_NAME], XCB_GET_PROPERTY_TYPE_ANY, 1024);
  if (r && r->type != XCB_NONE && r->value_len == 0)
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, w, atoms[WM_NAME], XCB_ATOM_STRING, 8, strlen(unnamed), unnamed);
  free(r);

  r = get_property(w, atoms[NET_WM_NAME], atoms[UTF8_STRING], 1024);
  if (r && r->value_len == 0)
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, w, atoms[NET_WM_NAME], atoms[UTF8_STRING], 8, strlen(unnamed), unnamed);
  free(r);
}

static void manage(xcb_window_t w, int already_mapped) {
  client_t *c = find_client(w);
  if (!c && !(c = create_client(w)))
    return;

  uint32_t mask = XCB_EVENT_MASK_FOCUS_CHANGE;
  xcb_change_window_attributes(conn, w, XCB_CW_EVENT_MASK, &mask);
  set_default_names(w);

  c->dock = has_atom(w, atoms[NET_WM_WINDOW_TYPE], atoms[NET_WM_WINDOW_TYPE_DOCK]);
  c->splash = has_atom(w, atoms[NET_WM_WINDOW_TYPE], atoms[NET_WM_WINDOW_TYPE_SPLASH]);
  c->above = has_atom(w, atoms[NET_WM_STATE], atoms[NET_WM_STATE_ABOVE]);
  load_fullscreen_monitors(c);

  if (!c->dock && !c->splash && has_atom(w, atoms[NET_WM_STATE], atoms[NET_WM_STATE_FULLSCREEN]))
    enter_fullscreen(c);
  else
    c->fullscreen = 0;

  c->mapped = 1;
  set_wm_state(w, 1);
  update_client_list();
  if (!already_mapped)
    xcb_map_window(conn, w);

  if (c->splash || c->dock) {
    raise_window(w);
    return;
  }
  if (already_mapped)
    c->focus_order = ++focus_counter;
  else
    focus_client(c, 0);
  restack();
}

static void unmanage(xcb_window_t w, int destroyed) {
  client_t *c = find_client(w);
  if (!c)
    return;

  int was_active = w == active_window;
  if (destroyed) {
    remove_client(c);
  } else {
    if (!c->mapped)
      return;
    c->mapped = 0;
    c->focus_order = 0;
    set_wm_state(w, 0);
  }
  update_client_list();

  if (was_active) {
    set_active(XCB_WINDOW_NONE);
    focus_next();
  }
}

static void handle_client_message(xcb_client_message_event_t *ev) {
  xcb_window_t w = ev->window;
  client_t *c = find_client(w);
  if (ev->format != 32)
    return;

  if (ev->type == atoms[NET_WM_STATE]) {
    uint32_t action = ev->data.data32[0];
    for (int i = 1; i <= 2; i++) {
      xcb_atom_t state = ev->data.data32[i];
      if (state != atoms[NET_WM_STATE_ABOVE] && state != atoms[NET_WM_STATE_FULLSCREEN])
        continue;

      if (!c || !c->mapped) {
        int on = action == 1 || (action == 2 && !has_atom(w, atoms[NET_WM_STATE], state));
        set_state_atom(w, state, on);
      } else if (state == atoms[NET_WM_STATE_ABOVE]) {
        c->above = action == 1 || (action == 2 && !c->above);
        set_state_atom(w, state, c->above);
        if (c->above)
          raise_window(w);
      } else if (!c->dock && !c->splash) {
        if (action == 1 || (action == 2 && !c->fullscreen))
          enter_fullscreen(c);
        else
          leave_fullscreen(c);
      }
    }
    restack();
  } else if (ev->type == atoms[NET_WM_FULLSCREEN_MONITORS]) {
    int32_t refs[4] = { ev->data.data32[0], ev->data.data32[1], ev->data.data32[2], ev->data.data32[3] };
    LOG("_NET_WM_FULLSCREEN_MONITORS %d %d %d %d for 0x%08x", refs[0], refs[1], refs[2], refs[3], w);
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, w, atoms[NET_WM_FULLSCREEN_MONITORS], XCB_ATOM_CARDINAL, 32, 4, refs);
    if (c && c->mapped && !c->dock && !c->splash) {
      set_fullscreen_monitors(c, refs);
      if (c->fullscreen) {
        apply_fullscreen(c);
        restack();
      }
    }
  } else if (ev->type == atoms[NET_ACTIVE_WINDOW]) {
    if (!c || !c->mapped || !is_viewable(w))
      return;
    raise_window(w);
    focus_client(c, ev->data.data32[1]);
    restack();
  } else if (ev->type == atoms[NET_CLOSE_WINDOW]) {
    if (c && (c->dock || c->splash))
      return;
    if (has_atom(w, atoms[WM_PROTOCOLS], atoms[WM_DELETE_WINDOW])) {
      xcb_client_message_event_t msg;
      memset(&msg, 0, sizeof(msg));
      msg.response_type = XCB_CLIENT_MESSAGE;
      msg.window = w;
      msg.type = atoms[WM_PROTOCOLS];
      msg.format = 32;
      msg.data.data32[0] = atoms[WM_DELETE_WINDOW];
      msg.data.data32[1] = ev->data.data32[0] ? ev->data.data32[0] : XCB_CURRENT_TIME;
      xcb_send_event(conn, 0, w, XCB_EVENT_MASK_NO_EVENT, (const char *)&msg);
    } else {
      xcb_kill_client(conn, w);
    }
  }
}

static void handle_configure_request(xcb_configure_request_event_t *ev) {
  client_t *c = find_client(ev->window);
  int fullscreen = c && c->fullscreen;
  static const uint16_t fields[] = {
    XCB_CONFIG_WINDOW_X, XCB_CONFIG_WINDOW_Y, XCB_CONFIG_WINDOW_WIDTH, XCB_CONFIG_WINDOW_HEIGHT,
    XCB_CONFIG_WINDOW_BORDER_WIDTH, XCB_CONFIG_WINDOW_SIBLING, XCB_CONFIG_WINDOW_STACK_MODE
  };
  uint32_t requested[] = {
    (uint32_t)(int32_t)ev->x, (uint32_t)(int32_t)ev->y, ev->width, ev->height,
    ev->border_width, ev->sibling, ev->stack_mode
  };
  uint32_t values[7];
  uint16_t mask = 0;
  int n = 0;

  for (int i = 0; i < 7; i++) {
    if (!(ev->value_mask & fields[i]) || (fullscreen && i < 5))
      continue;
    mask |= fields[i];
    values[n++] = requested[i];
  }
  if (mask)
    xcb_configure_window(conn, ev->window, mask, values);

  if (fullscreen) {
    xcb_get_geometry_reply_t *g = get_geometry(ev->window);
    if (g) {
      send_configure_notify(ev->window, g->x, g->y, g->width, g->height, g->border_width);
      free(g);
    }
  }
  if ((mask & XCB_CONFIG_WINDOW_STACK_MODE) && !(c && (c->dock || c->above)))
    restack();
}

static void handle_focus_in(xcb_focus_in_event_t *ev) {
  if (ev->mode != XCB_NOTIFY_MODE_NORMAL || ev->detail == XCB_NOTIFY_DETAIL_POINTER ||
      ev->detail == XCB_NOTIFY_DETAIL_POINTER_ROOT || ev->detail == XCB_NOTIFY_DETAIL_NONE)
    return;

  client_t *c = find_client(ev->event);
  if (!c || !focusable(c) || ev->event == active_window)
    return;
  c->focus_order = ++focus_counter;
  set_active(ev->event);
}

static void handle_focus_out(xcb_focus_out_event_t *ev) {
  if (ev->mode != XCB_NOTIFY_MODE_NORMAL || ev->detail == XCB_NOTIFY_DETAIL_INFERIOR || ev->detail == XCB_NOTIFY_DETAIL_POINTER ||
      ev->detail == XCB_NOTIFY_DETAIL_POINTER_ROOT || ev->detail == XCB_NOTIFY_DETAIL_NONE || ev->event != active_window)
    return;

  xcb_get_input_focus_reply_t *f = xcb_get_input_focus_reply(conn, xcb_get_input_focus(conn), NULL);
  if (!f)
    return;
  xcb_window_t now = f->focus;
  free(f);

  if (now == XCB_NONE || now == XCB_INPUT_FOCUS_POINTER_ROOT || now == root) {
    client_t *c = find_client(ev->event);
    if (c && !is_viewable(c->window))
      c->focus_order = 0;
    focus_next();
  }
}

static long long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void handle_randr_event(xcb_generic_event_t *event) {
  uint8_t type = event->response_type & ~0x80;
  if (type == randr_event_base + XCB_RANDR_NOTIFY) {
    uint8_t sub = ((xcb_randr_notify_event_t *)event)->subCode;
    if (sub != XCB_RANDR_NOTIFY_CRTC_CHANGE && sub != XCB_RANDR_NOTIFY_OUTPUT_CHANGE)
      return;
  }
  query_monitors();
  if (monitor_count > 0 && layout_changed()) {
    apply_layout();
    pack_at = now_ms() + 500;
  }
}

static void handle_event(xcb_generic_event_t *ev) {
  uint8_t type = ev->response_type & ~0x80;

  if (type == 0) {
    xcb_generic_error_t *e = (xcb_generic_error_t *)ev;
    if (e->error_code != XCB_WINDOW)
      LOG("X error %d (major %d, minor %d, resource 0x%08x)", e->error_code, e->major_code, e->minor_code, e->resource_id);
  } else if (type == randr_event_base + XCB_RANDR_SCREEN_CHANGE_NOTIFY || type == randr_event_base + XCB_RANDR_NOTIFY) {
    handle_randr_event(ev);
  } else if (type == XCB_GE_GENERIC) {
    xcb_ge_generic_event_t *ge = (xcb_ge_generic_event_t *)ev;
    if (has_xi2 && ge->extension == xinput_opcode && ge->event_type == XCB_INPUT_HIERARCHY &&
        (((xcb_input_hierarchy_event_t *)ev)->flags & (XCB_INPUT_HIERARCHY_MASK_SLAVE_ADDED | XCB_INPUT_HIERARCHY_MASK_SLAVE_REMOVED | XCB_INPUT_HIERARCHY_MASK_DEVICE_ENABLED)))
      update_touch_devices();
  } else if (type == XCB_MAP_REQUEST) {
    manage(((xcb_map_request_event_t *)ev)->window, 0);
  } else if (type == XCB_UNMAP_NOTIFY) {
    unmanage(((xcb_unmap_notify_event_t *)ev)->window, 0);
  } else if (type == XCB_DESTROY_NOTIFY) {
    unmanage(((xcb_destroy_notify_event_t *)ev)->window, 1);
  } else if (type == XCB_CONFIGURE_REQUEST) {
    handle_configure_request((xcb_configure_request_event_t *)ev);
  } else if (type == XCB_CLIENT_MESSAGE) {
    handle_client_message((xcb_client_message_event_t *)ev);
  } else if (type == XCB_FOCUS_IN) {
    handle_focus_in((xcb_focus_in_event_t *)ev);
  } else if (type == XCB_FOCUS_OUT) {
    handle_focus_out((xcb_focus_out_event_t *)ev);
  }
}


static void watch_wallpaper(const char *path) {
  snprintf(wallpaper_path, sizeof(wallpaper_path), "%s", path);
  snprintf(wallpaper_dir, sizeof(wallpaper_dir), "%s", path);
  char *slash = strrchr(wallpaper_dir, '/');
  if (slash) {
    wallpaper_file = wallpaper_path + (slash - wallpaper_dir) + 1;
    slash[slash == wallpaper_dir ? 1 : 0] = '\0';
  } else {
    wallpaper_file = wallpaper_path;
    strcpy(wallpaper_dir, ".");
  }

  wallpaper_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (wallpaper_fd >= 0 && inotify_add_watch(wallpaper_fd, wallpaper_dir, IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE | IN_MOVED_FROM) < 0) {
    close(wallpaper_fd);
    wallpaper_fd = -1;
  }
  if (wallpaper_fd < 0)
    LOG("Cannot watch %s (%s); wallpaper will not reload", wallpaper_dir, strerror(errno));
}

static int wallpaper_changed(void) {
  char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
  int changed = 0;
  ssize_t len;

  while ((len = read(wallpaper_fd, buf, sizeof(buf))) > 0) {
    for (char *p = buf; p < buf + len; ) {
      struct inotify_event *ev = (struct inotify_event *)p;
      p += sizeof(*ev) + ev->len;
      if (ev->mask & IN_IGNORED) {
        LOG("Wallpaper directory %s is gone; wallpaper will not reload", wallpaper_dir);
        close(wallpaper_fd);
        wallpaper_fd = -1;
        return changed;
      }
      if (!ev->len || strcmp(ev->name, wallpaper_file) != 0)
        continue;
      if (ev->mask & (IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE))
        changed = 1;
      else
        LOG("Wallpaper file removed; keeping the current image");
    }
  }
  return changed;
}

static xcb_generic_event_t *wait_for_event(void) {
  static long long reload_at = -1;
  int xfd = xcb_get_file_descriptor(conn);

  for (;;) {
    xcb_generic_event_t *ev = xcb_poll_for_event(conn);
    if (ev)
      return ev;
    if (xcb_connection_has_error(conn))
      return NULL;

    int timeout = -1;
    long long next = reload_at < 0 ? pack_at : pack_at < 0 ? reload_at : reload_at < pack_at ? reload_at : pack_at;
    if (next >= 0) {
      long long left = next - now_ms();
      timeout = left > 0 ? (int)left : 0;
    }

    struct pollfd fds[2] = { { .fd = xfd, .events = POLLIN }, { .fd = wallpaper_fd, .events = POLLIN } };
    int nfds = wallpaper_fd >= 0 ? 2 : 1;
    if (poll(fds, nfds, timeout) < 0 && errno != EINTR) {
      LOG("poll failed: %s", strerror(errno));
      return NULL;
    }

    if (nfds == 2 && (fds[1].revents & POLLIN) && wallpaper_changed())
      reload_at = now_ms() + 250;

    if (pack_at >= 0 && now_ms() >= pack_at) {
      pack_at = -1;
      if (only_sizes_changed())
        pack_monitors();
      remember_settled_layout();
      xcb_flush(conn);
    }

    if (reload_at >= 0 && now_ms() >= reload_at) {
      reload_at = -1;
      if (load_wallpaper(wallpaper_path)) {
        LOG("Wallpaper reloaded from %s (%dx%d)", wallpaper_path, wallpaper_width, wallpaper_height);
        draw_wallpaper();
      }
      xcb_flush(conn);
    }
  }
}

static int extension_present(xcb_extension_t *ext) {
  const xcb_query_extension_reply_t *r = xcb_get_extension_data(conn, ext);
  return r && r->present;
}

static void setup(void) {
  xcb_intern_atom_cookie_t cookies[ATOM_COUNT];
  for (int i = 0; i < ATOM_COUNT; i++)
    cookies[i] = xcb_intern_atom(conn, 0, strlen(atom_names[i]), atom_names[i]);
  for (int i = 0; i < ATOM_COUNT; i++) {
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(conn, cookies[i], NULL);
    atoms[i] = r ? r->atom : XCB_ATOM_NONE;
    free(r);
  }

  support_window = xcb_generate_id(conn);
  uint32_t override_redirect = 1;
  xcb_create_window(conn, 0, support_window, root, -1, -1, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_OVERRIDE_REDIRECT, &override_redirect);
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root, atoms[NET_SUPPORTING_WM_CHECK], XCB_ATOM_WINDOW, 32, 1, &support_window);
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, support_window, atoms[NET_SUPPORTING_WM_CHECK], XCB_ATOM_WINDOW, 32, 1, &support_window);
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, root, atoms[NET_SUPPORTED], XCB_ATOM_ATOM, 32, NET_SUPPORTED, atoms);
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, support_window, atoms[WM_NAME], XCB_ATOM_STRING, 8, 5, "SinWM");
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, support_window, atoms[NET_WM_NAME], atoms[UTF8_STRING], 8, 5, "SinWM");
  xcb_change_property(conn, XCB_PROP_MODE_REPLACE, support_window, atoms[WM_CLASS], XCB_ATOM_STRING, 8, sizeof("sinwm\0SinWM"), "sinwm\0SinWM");
  xcb_delete_property(conn, root, atoms[NET_ACTIVE_WINDOW]);
  update_client_list();

  xcb_pixmap_t pm = xcb_generate_id(conn);
  xcb_cursor_t cursor = xcb_generate_id(conn);
  xcb_gcontext_t gc = xcb_generate_id(conn);
  uint32_t zero = 0;
  xcb_create_pixmap(conn, 1, pm, root, 1, 1);
  xcb_create_gc(conn, gc, pm, XCB_GC_FOREGROUND, &zero);
  xcb_poly_fill_rectangle(conn, pm, gc, 1, &(xcb_rectangle_t){ 0, 0, 1, 1 });
  xcb_free_gc(conn, gc);
  xcb_create_cursor(conn, cursor, pm, pm, 0, 0, 0, 0, 0, 0, 0, 0);
  xcb_free_pixmap(conn, pm);
  xcb_change_window_attributes(conn, root, XCB_CW_CURSOR, &cursor);
  xcb_free_cursor(conn, cursor);

  if (extension_present(&xcb_xfixes_id)) {
    free(xcb_xfixes_query_version_reply(conn, xcb_xfixes_query_version(conn, 4, 0), NULL));
    xcb_xfixes_hide_cursor(conn, root);
  }

  xcb_set_screen_saver(conn, 0, 0, XCB_BLANKING_NOT_PREFERRED, XCB_EXPOSURES_ALLOWED);
  if (extension_present(&xcb_dpms_id)) {
    free(xcb_dpms_get_version_reply(conn, xcb_dpms_get_version(conn, 1, 1), NULL));
    xcb_dpms_disable(conn);
  }

  if (extension_present(&xcb_input_id)) {
    xcb_input_xi_query_version_reply_t *v = xcb_input_xi_query_version_reply(conn, xcb_input_xi_query_version(conn, 2, 2), NULL);
    has_xi2 = v && v->major_version >= 2;
    free(v);
  }
  if (has_xi2) {
    xinput_opcode = xcb_get_extension_data(conn, &xcb_input_id)->major_opcode;
    struct { xcb_input_event_mask_t head; uint32_t mask; } evmask = { { XCB_INPUT_DEVICE_ALL, 1 }, XCB_INPUT_XI_EVENT_MASK_HIERARCHY };
    xcb_input_xi_select_events(conn, root, 1, &evmask.head);
  } else {
    LOG("XInput 2 is not available; touch calibration disabled");
  }
}

static void adopt_existing_windows(void) {
  xcb_query_tree_reply_t *tree = xcb_query_tree_reply(conn, xcb_query_tree(conn, root), NULL);
  if (!tree)
    return;

  xcb_window_t *children = xcb_query_tree_children(tree);
  int len = xcb_query_tree_children_length(tree), adopted = 0;
  for (int i = 0; i < len; i++) {
    if (children[i] != support_window && is_viewable(children[i])) {
      manage(children[i], 1);
      adopted++;
    }
  }
  free(tree);

  if (adopted) {
    LOG("Adopted %d existing window(s)", adopted);
    focus_next();
  }
}

int main(void) {
  conn = xcb_connect(NULL, NULL);
  if (xcb_connection_has_error(conn)) {
    LOG("Unable to connect to the X server");
    return -1;
  }
  screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
  root = screen->root;

  uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_FOCUS_CHANGE;
  xcb_generic_error_t *error = xcb_request_check(conn, xcb_change_window_attributes_checked(conn, root, XCB_CW_EVENT_MASK, &mask));
  if (error) {
    LOG("Another window manager is already running (error code %d).", error->error_code);
    free(error);
    xcb_disconnect(conn);
    return -1;
  }

  xcb_randr_query_version_reply_t *v = extension_present(&xcb_randr_id)
    ? xcb_randr_query_version_reply(conn, xcb_randr_query_version(conn, 1, 5), NULL) : NULL;
  if (!v || v->major_version < 1 || (v->major_version == 1 && v->minor_version < 5)) {
    LOG("RandR 1.5 or newer is required.");
    free(v);
    xcb_disconnect(conn);
    return -1;
  }
  free(v);
  randr_event_base = xcb_get_extension_data(conn, &xcb_randr_id)->first_event;
  xcb_randr_select_input(conn, root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE | XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE | XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE);

  setup();

  const char *home = getenv("HOME");
  char path[1024];
  snprintf(path, sizeof(path), "%s/.sinwm.png", home ? home : "");
  watch_wallpaper(path);
  load_wallpaper(path);

  query_monitors();
  adopt_existing_windows();
  apply_layout();
  remember_settled_layout();
  xcb_flush(conn);

  xcb_generic_event_t *ev;
  while ((ev = wait_for_event())) {
    handle_event(ev);
    free(ev);
    xcb_flush(conn);
  }

  LOG("X connection closed");
  if (!xcb_connection_has_error(conn)) {
    xcb_delete_property(conn, root, atoms[NET_ACTIVE_WINDOW]);
    xcb_delete_property(conn, root, atoms[XROOTPMAP_ID]);
    xcb_delete_property(conn, root, atoms[ESETROOT_PMAP_ID]);
    if (root_pixmap != XCB_PIXMAP_NONE)
      xcb_free_pixmap(conn, root_pixmap);
    xcb_destroy_window(conn, support_window);
    xcb_flush(conn);
  }
  if (wallpaper_fd >= 0)
    close(wallpaper_fd);
  free(wallpaper_pixels);
  xcb_disconnect(conn);
  return 0;
}
