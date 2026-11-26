/* tray.c — Todo 的顶栏指示器（StatusNotifierItem + com.canonical.dbusmenu）
 *
 * 直接把未完成/过期数量显示在 tooltip 与菜单里，点图标唤出窗口。
 * 与 uquick 那套同源：纯 GDBus 手写，不引 libayatana-appindicator（GTK3）。
 *
 * 图标：IconName 走 io.github.suveng.todo（meson 装到 /usr/share/icons/hicolor），
 * IconPixmap 用 cairo 现画兜底 —— GNOME Shell 的 XDG_DATA_DIRS 不含 ~/.local/share，
 * 图标名必须能被系统图标主题查到。
 */
#include "todo.h"

#include <gtk/gtk.h>
#include <cairo.h>
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

#define SNI_PATH  "/StatusNotifierItem"
#define MENU_PATH "/MenuBar"

#define MENU_OPEN    1
#define MENU_SEP1    2
#define MENU_COUNT   3
#define MENU_SEP2    4
#define MENU_QUIT    5

static GDBusConnection *bus;
static guint  sni_reg, menu_reg;
static guint32 revision = 1;
static GtkWindow *tray_win;
static int stat_open, stat_overdue, stat_today;

static const char sni_xml[] =
  "<node><interface name='org.kde.StatusNotifierItem'>"
  " <property name='Category' type='s' access='read'/>"
  " <property name='Id' type='s' access='read'/>"
  " <property name='Title' type='s' access='read'/>"
  " <property name='Status' type='s' access='read'/>"
  " <property name='IconName' type='s' access='read'/>"
  " <property name='IconPixmap' type='a(iiay)' access='read'/>"
  " <property name='Menu' type='o' access='read'/>"
  " <property name='ItemIsMenu' type='b' access='read'/>"
  " <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
  " <method name='Activate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
  " <method name='SecondaryActivate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
  " <method name='ContextMenu'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
  " <method name='Scroll'><arg type='i' direction='in'/><arg type='s' direction='in'/></method>"
  " <signal name='NewIcon'/><signal name='NewStatus'><arg type='s'/></signal>"
  "</interface></node>";

static const char menu_xml[] =
  "<node><interface name='com.canonical.dbusmenu'>"
  " <property name='Version' type='u' access='read'/>"
  " <property name='TextDirection' type='s' access='read'/>"
  " <property name='Status' type='s' access='read'/>"
  " <property name='IconThemePath' type='as' access='read'/>"
  " <method name='GetLayout'>"
  "  <arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='as' direction='in'/>"
  "  <arg type='u' direction='out'/><arg type='(ia{sv}av)' direction='out'/></method>"
  " <method name='GetGroupProperties'>"
  "  <arg type='ai' direction='in'/><arg type='as' direction='in'/>"
  "  <arg type='a(ia{sv})' direction='out'/></method>"
  " <method name='GetProperty'><arg type='i' direction='in'/><arg type='s' direction='in'/>"
  "  <arg type='v' direction='out'/></method>"
  " <method name='Event'><arg type='i' direction='in'/><arg type='s' direction='in'/>"
  "  <arg type='v' direction='in'/><arg type='u' direction='in'/></method>"
  " <method name='EventGroup'><arg type='a(isvu)' direction='in'/><arg type='ai' direction='out'/></method>"
  " <method name='AboutToShow'><arg type='i' direction='in'/><arg type='b' direction='out'/></method>"
  " <method name='AboutToShowGroup'><arg type='ai' direction='in'/>"
  "  <arg type='ai' direction='out'/><arg type='ai' direction='out'/></method>"
  " <signal name='LayoutUpdated'><arg type='u'/><arg type='i'/></signal>"
  " <signal name='ItemsPropertiesUpdated'><arg type='a(ia{sv})'/><arg type='a(ias)'/></signal>"
  "</interface></node>";

/* ---------- 图标：勾选圆环（与 desktop 图标同款配色） ---------- */

static void draw_icon(cairo_t *cr, double size, gboolean small) {
  double s = size / 128.0;
  double r = 31 * s;
  cairo_new_sub_path(cr);
  cairo_arc(cr, 4 * s + r, 4 * s + r, r, M_PI, 1.5 * M_PI);
  cairo_arc(cr, 124 * s - r, 4 * s + r, r, 1.5 * M_PI, 0);
  cairo_arc(cr, 124 * s - r, 124 * s - r, r, 0, 0.5 * M_PI);
  cairo_arc(cr, 4 * s + r, 124 * s - r, r, 0.5 * M_PI, M_PI);
  cairo_close_path(cr);
  cairo_pattern_t *g = cairo_pattern_create_linear(10, 4, 118, 124);
  cairo_pattern_add_color_stop_rgb(g, 0.0, 0.290, 0.871, 0.502);   /* #4ADE80 */
  cairo_pattern_add_color_stop_rgb(g, 0.5, 0.133, 0.773, 0.369);   /* #22C55E */
  cairo_pattern_add_color_stop_rgb(g, 1.0, 0.082, 0.502, 0.239);   /* #15803D */
  cairo_set_source(cr, g);
  cairo_fill(cr);
  cairo_pattern_destroy(g);

  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  cairo_set_line_width(cr, (small ? 16 : 13) * s);
  cairo_set_source_rgb(cr, 1, 1, 1);
  cairo_move_to(cr, 34 * s, 66 * s);
  cairo_line_to(cr, 54 * s, 86 * s);
  cairo_line_to(cr, 94 * s, 42 * s);
  cairo_stroke(cr);
}

static GVariant *build_pixmaps(void) {
  static const int sizes[] = { 22, 44, 88 };
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiay)"));
  for (gsize k = 0; k < G_N_ELEMENTS(sizes); k++) {
    int w = sizes[k], h = sizes[k];
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(surf);
    cairo_scale(cr, (double)w / 128.0, (double)h / 128.0);
    draw_icon(cr, 128.0, w <= 24);
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    unsigned char *data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    unsigned char *argb = g_malloc((gsize)w * h * 4);
    for (int y = 0; y < h; y++) {
      guint32 *row = (guint32 *)(data + y * stride);
      for (int x = 0; x < w; x++) {
        guint32 px = row[x];
        unsigned a = (px >> 24) & 0xff, r0 = (px >> 16) & 0xff;
        unsigned g0 = (px >> 8) & 0xff, b0 = px & 0xff;
        if (a && a < 255) {
          r0 = MIN(255u, r0 * 255 / a);
          g0 = MIN(255u, g0 * 255 / a);
          b0 = MIN(255u, b0 * 255 / a);
        }
        gsize off = ((gsize)y * w + x) * 4;
        argb[off] = (unsigned char)a; argb[off + 1] = (unsigned char)r0;
        argb[off + 2] = (unsigned char)g0; argb[off + 3] = (unsigned char)b0;
      }
    }
    cairo_surface_destroy(surf);
    g_variant_builder_add(&b, "(ii@ay)", w, h,
                          g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, argb,
                                                    (gsize)w * h * 4, 1));
    g_free(argb);
  }
  return g_variant_builder_end(&b);
}

/* ---------- dbusmenu ---------- */

static char *count_label(void) {
  if (!stat_open) return g_strdup("没有未完成待办");
  if (stat_overdue) return g_strdup_printf("过期 %d 项 · 今天 %d 项 · 共 %d 项",
                                           stat_overdue, stat_today, stat_open);
  if (stat_today) return g_strdup_printf("今天 %d 项 · 共 %d 项未完成", stat_today, stat_open);
  return g_strdup_printf("%d 项未完成", stat_open);
}

static GVariant *menu_props(int id) {
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
  switch (id) {
    case 0:
      g_variant_builder_add(&b, "{sv}", "children-display", g_variant_new_string("submenu"));
      break;
    case MENU_OPEN:
      g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string("打开待办"));
      break;
    case MENU_SEP1: case MENU_SEP2:
      g_variant_builder_add(&b, "{sv}", "type", g_variant_new_string("separator"));
      break;
    case MENU_COUNT: {
      char *l = count_label();
      g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string(l));
      g_free(l);
      g_variant_builder_add(&b, "{sv}", "enabled", g_variant_new_boolean(FALSE));
      break;
    }
    case MENU_QUIT:
      g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string("退出"));
      break;
    default: break;
  }
  g_variant_builder_add(&b, "{sv}", "visible", g_variant_new_boolean(TRUE));
  return g_variant_builder_end(&b);
}

static GVariant *layout_item(int id, int depth) {
  static const int root[] = { MENU_OPEN, MENU_SEP1, MENU_COUNT, MENU_SEP2, MENU_QUIT };
  GVariantBuilder children;
  g_variant_builder_init(&children, G_VARIANT_TYPE("av"));
  if (id == 0 && depth != 0)
    for (gsize i = 0; i < G_N_ELEMENTS(root); i++)
      g_variant_builder_add(&children, "v", layout_item(root[i], depth - 1));
  return g_variant_new("(i@a{sv}@av)", id, menu_props(id), g_variant_builder_end(&children));
}

static void emit_layout_updated(void) {
  if (!bus) return;
  revision++;
  g_dbus_connection_emit_signal(bus, NULL, MENU_PATH, "com.canonical.dbusmenu",
                                "LayoutUpdated", g_variant_new("(ui)", revision, 0), NULL);
  g_dbus_connection_emit_signal(bus, NULL, SNI_PATH, "org.kde.StatusNotifierItem",
                                "NewToolTip", NULL, NULL);
}

static void menu_activate(int id) {
  switch (id) {
    case MENU_OPEN:
      if (tray_win) {
        gtk_widget_set_visible(GTK_WIDGET(tray_win), TRUE);
        gtk_window_present(tray_win);
      }
      break;
    case MENU_QUIT:
      /* 数据每次改动都已落盘，直接退出即可 */
      exit(0);
      break;
    default: break;
  }
}

static void on_menu_call(GDBusConnection *conn, const char *sender, const char *path,
                         const char *iface, const char *method, GVariant *params,
                         GDBusMethodInvocation *inv, gpointer data) {
  (void)conn; (void)sender; (void)path; (void)iface; (void)data;

  if (g_strcmp0(method, "GetLayout") == 0) {
    int parent = 0, depth = 0;
    GVariant *names = NULL;
    g_variant_get(params, "(ii@as)", &parent, &depth, &names);
    g_variant_unref(names);
    g_dbus_method_invocation_return_value(
        inv, g_variant_new("(u@(ia{sv}av))", revision, layout_item(parent, depth)));
    return;
  }
  if (g_strcmp0(method, "GetGroupProperties") == 0) {
    GVariant *ids = NULL;
    const char **names = NULL;
    g_variant_get(params, "(@ai^as)", &ids, &names);
    g_free(names);
    GVariantBuilder out;
    g_variant_builder_init(&out, G_VARIANT_TYPE("a(ia{sv})"));
    GVariantIter it;
    g_variant_iter_init(&it, ids);
    gint32 id;
    while (g_variant_iter_next(&it, "i", &id))
      g_variant_builder_add(&out, "(i@a{sv})", id, menu_props(id));
    g_variant_unref(ids);
    g_dbus_method_invocation_return_value(inv,
        g_variant_new("(@a(ia{sv}))", g_variant_builder_end(&out)));
    return;
  }
  if (g_strcmp0(method, "GetProperty") == 0) {
    gint32 id = 0;
    const char *name = NULL;
    g_variant_get(params, "(i&s)", &id, &name);
    GVariant *props = menu_props(id);
    GVariant *v = g_variant_lookup_value(props, name, NULL);
    g_variant_unref(props);
    if (!v) {
      g_dbus_method_invocation_return_dbus_error(inv, "com.canonical.dbusmenu.Error",
                                                 "no such property");
      return;
    }
    g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", v));
    return;
  }
  if (g_strcmp0(method, "Event") == 0) {
    gint32 id = 0; const char *event = NULL; GVariant *v = NULL; guint32 ts = 0;
    g_variant_get(params, "(i&s@vu)", &id, &event, &v, &ts);
    g_variant_unref(v);
    if (g_strcmp0(event, "clicked") == 0) menu_activate(id);
    else if (g_strcmp0(event, "about-to-show") == 0) emit_layout_updated();
    g_dbus_method_invocation_return_value(inv, NULL);
    return;
  }
  if (g_strcmp0(method, "EventGroup") == 0) {
    GVariant *events = NULL;
    g_variant_get(params, "(@a(isvu))", &events);
    GVariantIter it;
    g_variant_iter_init(&it, events);
    gint32 id; const char *event; GVariant *v; guint32 ts;
    while (g_variant_iter_next(&it, "(i&s@vu)", &id, &event, &v, &ts)) {
      if (g_strcmp0(event, "clicked") == 0) menu_activate(id);
      g_variant_unref(v);
    }
    g_variant_unref(events);
    g_dbus_method_invocation_return_value(inv, g_variant_new("(ai)", NULL));
    return;
  }
  if (g_strcmp0(method, "AboutToShow") == 0) {
    g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", TRUE));
    return;
  }
  if (g_strcmp0(method, "AboutToShowGroup") == 0) {
    g_dbus_method_invocation_return_value(inv, g_variant_new("(aiai)", NULL, NULL));
    return;
  }
  g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod",
                                             method);
}

static GVariant *on_menu_prop(GDBusConnection *c, const char *s, const char *p,
                              const char *i, const char *prop, GError **e, gpointer d) {
  (void)c; (void)s; (void)p; (void)i; (void)e; (void)d;
  if (g_strcmp0(prop, "Version") == 0) return g_variant_new_uint32(3);
  if (g_strcmp0(prop, "TextDirection") == 0) return g_variant_new_string("ltr");
  if (g_strcmp0(prop, "Status") == 0) return g_variant_new_string("normal");
  if (g_strcmp0(prop, "IconThemePath") == 0) return g_variant_new_strv(NULL, 0);
  return NULL;
}

/* ---------- SNI ---------- */

static GVariant *on_sni_prop(GDBusConnection *c, const char *s, const char *p,
                             const char *i, const char *prop, GError **e, gpointer d) {
  (void)c; (void)s; (void)p; (void)i; (void)e; (void)d;
  if (g_strcmp0(prop, "Category") == 0) return g_variant_new_string("ApplicationStatus");
  if (g_strcmp0(prop, "Id") == 0) return g_variant_new_string("todo");
  if (g_strcmp0(prop, "Title") == 0) return g_variant_new_string("待办");
  if (g_strcmp0(prop, "Status") == 0) return g_variant_new_string("Active");
  if (g_strcmp0(prop, "IconName") == 0) {
    /* snap 里图标不在宿主主题中，直接给绝对路径（扩展对 name[0]=='/' 走文件加载） */
    const char *inst = g_getenv("SNAP_INSTANCE_NAME");
    if (inst && *inst) {
      static char *path;
      if (!path) path = g_strdup_printf("/snap/%s/current/meta/gui/icon.svg", inst);
      return g_variant_new_string(path);
    }
    return g_variant_new_string("io.github.suveng.todo");
  }
  if (g_strcmp0(prop, "IconPixmap") == 0) return build_pixmaps();
  if (g_strcmp0(prop, "Menu") == 0) return g_variant_new_object_path(MENU_PATH);
  if (g_strcmp0(prop, "ItemIsMenu") == 0) return g_variant_new_boolean(TRUE);
  if (g_strcmp0(prop, "ToolTip") == 0) {
    GVariantBuilder pix;
    g_variant_builder_init(&pix, G_VARIANT_TYPE("a(iiay)"));
    char *l = count_label();
    GVariant *v = g_variant_new("(s@a(iiay)ss)", "io.github.suveng.todo",
                                g_variant_builder_end(&pix), "待办", l);
    g_free(l);
    return v;
  }
  return NULL;
}

static void on_sni_call(GDBusConnection *c, const char *s, const char *p, const char *i,
                        const char *method, GVariant *params,
                        GDBusMethodInvocation *inv, gpointer d) {
  (void)c; (void)s; (void)p; (void)i; (void)params; (void)d;
  if (g_strcmp0(method, "Activate") == 0 || g_strcmp0(method, "SecondaryActivate") == 0)
    menu_activate(MENU_OPEN);
  else if (g_strcmp0(method, "ContextMenu") == 0)
    emit_layout_updated();
  g_dbus_method_invocation_return_value(inv, NULL);
}

static void register_with_watcher(void) {
  if (!bus) return;
  GError *err = NULL;
  GVariant *r = g_dbus_connection_call_sync(
      bus, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
      "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem",
      g_variant_new("(s)", SNI_PATH), NULL, G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
  if (r) g_variant_unref(r);
  if (!r && err) {
    g_printerr("todo: 注册托盘失败（没有 appindicator 扩展？）: %s\n", err->message);
    g_clear_error(&err);
  }
}

static void on_watcher_owner(GDBusConnection *c, const char *s, const char *p,
                             const char *i, const char *sig, GVariant *params,
                             gpointer d) {
  (void)c; (void)s; (void)p; (void)i; (void)sig; (void)d;
  const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
  g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
  if (g_strcmp0(name, "org.kde.StatusNotifierWatcher") == 0 && new_owner && *new_owner)
    register_with_watcher();
}

/* 供 ui.c 调用：窗口就绪后注册托盘 */
void todo_tray_init(GtkWindow *win) {
  tray_win = win;
  GError *err = NULL;
  bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
  if (!bus) { g_clear_error(&err); return; }

  GDBusNodeInfo *sni_node = g_dbus_node_info_new_for_xml(sni_xml, NULL);
  GDBusNodeInfo *menu_node = g_dbus_node_info_new_for_xml(menu_xml, NULL);
  if (!sni_node || !menu_node) return;

  static const GDBusInterfaceVTable sni_vt = { on_sni_call, on_sni_prop, NULL, { 0 } };
  static const GDBusInterfaceVTable menu_vt = { on_menu_call, on_menu_prop, NULL, { 0 } };

  sni_reg = g_dbus_connection_register_object(bus, SNI_PATH, sni_node->interfaces[0],
                                              &sni_vt, NULL, NULL, NULL);
  menu_reg = g_dbus_connection_register_object(bus, MENU_PATH, menu_node->interfaces[0],
                                              &menu_vt, NULL, NULL, NULL);
  g_dbus_node_info_unref(sni_node);
  g_dbus_node_info_unref(menu_node);
  if (!sni_reg || !menu_reg) return;

  char *name = g_strdup_printf("org.kde.StatusNotifierItem-%d-1", (int)getpid());
  GVariant *r = g_dbus_connection_call_sync(
      bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
      "RequestName", g_variant_new("(su)", name, 0u), NULL,
      G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
  if (r) g_variant_unref(r);
  g_free(name);

  register_with_watcher();
  g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
      "NameOwnerChanged", "/org/freedesktop/DBus", "org.kde.StatusNotifierWatcher",
      G_DBUS_SIGNAL_FLAGS_NONE, on_watcher_owner, NULL, NULL);
}

/* ui.c 每次刷新数据后调用，把数量同步到 tooltip/菜单 */
void todo_tray_update(int open, int overdue, int today) {
  stat_open = open; stat_overdue = overdue; stat_today = today;
  emit_layout_updated();
}
