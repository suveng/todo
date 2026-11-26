/* ui.c — GTK4 待办窗口（虚拟化列表）
 *
 * 性能要点：
 *  - 用 GtkListView + GListStore 而不是 GtkListBox：屏幕外的行不建控件，
 *    2000 条也只渲染可见的十几行；
 *  - 行控件在 factory 的 setup 里建一次，bind 时只改文字/CSS 类；
 *  - 排序用加载时缓存的 days（见 store.c），不做逐次比较的日期计算；
 *  - 外部（CLI / MCP / agent）改动 tasks.tsv 时靠 GFileMonitor 自动刷新。
 */
#include "todo.h"

#include <gtk/gtk.h>
#include <glib-unix.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/* ---------- 列表项对象 ---------- */

typedef struct {
  GObject  parent;
  int      id;
  gboolean done;
  char    *title;
  char    *due_text;
  gboolean overdue;
  gboolean today;
} TodoRow;

typedef struct { GObjectClass parent; } TodoRowClass;

#define TODO_TYPE_ROW (todo_row_get_type())
G_DEFINE_TYPE(TodoRow, todo_row, G_TYPE_OBJECT)

static void todo_row_finalize(GObject *o) {
  TodoRow *r = (TodoRow *)o;
  g_free(r->title);
  g_free(r->due_text);
  G_OBJECT_CLASS(todo_row_parent_class)->finalize(o);
}

static void todo_row_class_init(TodoRowClass *k) {
  G_OBJECT_CLASS(k)->finalize = todo_row_finalize;
}

static void todo_row_init(TodoRow *r) { (void)r; }

/* ---------- 状态 ---------- */

void todo_tray_init(GtkWindow *win);
void todo_tray_update(int open, int overdue, int today);

static GtkWidget *win, *view, *entry_title, *entry_due, *status, *filter;
static GListStore *store;
static GFileMonitor *monitor;
static gboolean updating;
static gint64 t_start;

#define FILTER_OPEN 0
#define FILTER_TODAY 1
#define FILTER_ALL 2

static void ui_reload(void);

/* ---------- 行控件 ---------- */

static void on_toggle(GtkCheckButton *cb, gpointer data) {
  (void)data;
  if (updating) return;
  GtkListItem *li = g_object_get_data(G_OBJECT(cb), "li");
  if (!li) return;
  TodoRow *r = gtk_list_item_get_item(li);
  if (!r) return;
  Tasks t = {0};
  tasks_load(&t);
  tasks_set_done(&t, r->id, gtk_check_button_get_active(cb));
  tasks_save(&t);
  tasks_free(&t);
  ui_reload();
}

static void on_delete(GtkButton *b, gpointer data) {
  (void)data;
  GtkListItem *li = g_object_get_data(G_OBJECT(b), "li");
  if (!li) return;
  TodoRow *r = gtk_list_item_get_item(li);
  if (!r) return;
  Tasks t = {0};
  tasks_load(&t);
  tasks_remove(&t, r->id);
  tasks_save(&t);
  tasks_free(&t);
  ui_reload();
}

static void setup_row(GtkSignalListItemFactory *f, GtkListItem *li, gpointer data) {
  (void)f; (void)data;
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  gtk_widget_set_margin_top(box, 6);
  gtk_widget_set_margin_bottom(box, 6);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 8);

  GtkWidget *cb = gtk_check_button_new();
  gtk_widget_set_valign(cb, GTK_ALIGN_CENTER);
  g_object_set_data(G_OBJECT(cb), "li", li);
  g_signal_connect(cb, "toggled", G_CALLBACK(on_toggle), NULL);

  GtkWidget *title = gtk_label_new(NULL);
  gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
  gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
  gtk_widget_set_hexpand(title, TRUE);

  GtkWidget *due = gtk_label_new(NULL);
  gtk_widget_set_valign(due, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class(due, "due");

  GtkWidget *del = gtk_button_new_from_icon_name("user-trash-symbolic");
  gtk_button_set_has_frame(GTK_BUTTON(del), FALSE);
  gtk_widget_set_valign(del, GTK_ALIGN_CENTER);
  gtk_widget_set_tooltip_text(del, "删除");
  g_object_set_data(G_OBJECT(del), "li", li);
  g_signal_connect(del, "clicked", G_CALLBACK(on_delete), NULL);

  gtk_box_append(GTK_BOX(box), cb);
  gtk_box_append(GTK_BOX(box), title);
  gtk_box_append(GTK_BOX(box), due);
  gtk_box_append(GTK_BOX(box), del);
  gtk_list_item_set_child(li, box);
}

static void bind_row(GtkSignalListItemFactory *f, GtkListItem *li, gpointer data) {
  (void)f; (void)data;
  TodoRow *r = gtk_list_item_get_item(li);
  GtkWidget *box = gtk_list_item_get_child(li);
  if (!r || !box) return;

  GtkWidget *cb = gtk_widget_get_first_child(box);
  GtkWidget *title = gtk_widget_get_next_sibling(cb);
  GtkWidget *due = gtk_widget_get_next_sibling(title);

  updating = TRUE;
  gtk_check_button_set_active(GTK_CHECK_BUTTON(cb), r->done);
  updating = FALSE;
  gtk_label_set_text(GTK_LABEL(title), r->title);
  gtk_label_set_text(GTK_LABEL(due), r->due_text ? r->due_text : "");

  if (r->done) gtk_widget_add_css_class(title, "done");
  else gtk_widget_remove_css_class(title, "done");

  gtk_widget_remove_css_class(due, "overdue");
  gtk_widget_remove_css_class(due, "today");
  if (!r->done) {
    if (r->overdue) gtk_widget_add_css_class(due, "overdue");
    else if (r->today) gtk_widget_add_css_class(due, "today");
  }
}

/* ---------- 数据 → 模型 ---------- */

static void ui_reload(void) {
  char *keep = g_strdup(gtk_editable_get_text(GTK_EDITABLE(entry_title)));
  Tasks t = {0};
  tasks_load(&t);
  tasks_sort(&t);

  int mode = gtk_drop_down_get_selected(GTK_DROP_DOWN(filter));
  int open = 0, overdue = 0, shown = 0;
  g_list_store_remove_all(store);

  for (int i = 0; i < t.n; i++) {
    Task *k = &t.v[i];
    if (!k->done) {
      open++;
      if (k->days < 0) overdue++;
    }
    gboolean visible = TRUE;
    if (mode == FILTER_OPEN) visible = !k->done;
    else if (mode == FILTER_TODAY) visible = !k->done && k->days <= 0;
    if (!visible) continue;

    TodoRow *r = g_object_new(TODO_TYPE_ROW, NULL);
    r->id = k->id;
    r->done = k->done;
    r->title = g_strdup(k->title);
    r->overdue = !k->done && k->days < 0;
    r->today = !k->done && k->days == 0;
    if (k->due) {
      if (k->days < -1) r->due_text = g_strdup_printf("过期 %d 天", -k->days);
      else if (k->days == -1) r->due_text = g_strdup("昨天");
      else if (k->days == 0) r->due_text = g_strdup("今天");
      else if (k->days == 1) r->due_text = g_strdup("明天");
      else if (k->days == 2) r->due_text = g_strdup("后天");
      else r->due_text = g_strdup_printf("%s（%d 天后）", k->due, k->days);
    } else {
      r->due_text = g_strdup("");
    }
    g_list_store_append(store, r);
    g_object_unref(r);
    shown++;
  }

  char *s = g_strdup_printf("%d 项未完成 · %d 项过期 · 当前显示 %d 项", open, overdue, shown);
  gtk_label_set_text(GTK_LABEL(status), s);
  g_free(s);

  int today = 0;
  for (int i = 0; i < t.n; i++)
    if (!t.v[i].done && t.v[i].days == 0) today++;
  todo_tray_update(open, overdue, today);
  gtk_editable_set_text(GTK_EDITABLE(entry_title), keep);
  g_free(keep);
  tasks_free(&t);
}

/* ---------- 事件 ---------- */

static void on_add(GtkWidget *w, gpointer data) {
  (void)w; (void)data;
  const char *title = gtk_editable_get_text(GTK_EDITABLE(entry_title));
  if (!title || !*title) return;
  char *trimmed = g_strdup(title);
  g_strstrip(trimmed);
  if (!*trimmed) { g_free(trimmed); return; }

  char *due = date_parse(gtk_editable_get_text(GTK_EDITABLE(entry_due)));
  Tasks t = {0};
  tasks_load(&t);
  tasks_add(&t, trimmed, due);
  tasks_save(&t);
  tasks_free(&t);
  g_free(due);
  g_free(trimmed);

  gtk_editable_set_text(GTK_EDITABLE(entry_title), "");
  gtk_editable_set_text(GTK_EDITABLE(entry_due), "");
  ui_reload();
  gtk_widget_grab_focus(entry_title);
}

static void on_filter_changed(GObject *o, GParamSpec *ps, gpointer data) {
  (void)o; (void)ps; (void)data;
  ui_reload();
}

static void on_file_changed(GFileMonitor *m, GFile *f, GFile *other,
                            GFileMonitorEvent ev, gpointer data) {
  (void)m; (void)f; (void)other; (void)ev; (void)data;
  ui_reload();
}

static const char *css =
  "label.done { opacity: 0.45; text-decoration: line-through; }\n"
  "label.due { font-size: 12px; opacity: 0.65; }\n"
  "label.overdue { color: #c01c28; opacity: 1; }\n"
  "label.today { color: #e66100; opacity: 1; }\n";

void ui_run(void) {
  gtk_init();

  GtkCssProvider *p = gtk_css_provider_new();
  gtk_css_provider_load_from_string(p, css);
  GdkDisplay *display = gdk_display_get_default();
  if (display)
    gtk_style_context_add_provider_for_display(display, GTK_STYLE_PROVIDER(p),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref(p);

  win = gtk_window_new();
  gtk_window_set_title(GTK_WINDOW(win), "待办");
  gtk_window_set_icon_name(GTK_WINDOW(win), "io.github.suveng.todo");
  gtk_window_set_default_size(GTK_WINDOW(win), 720, 520);
  /* 关窗口只是隐藏：托盘图标还在，菜单「打开待办」能再唤出来 */
  gtk_window_set_hide_on_close(GTK_WINDOW(win), TRUE);

  GtkWidget *hb = gtk_header_bar_new();
  gtk_window_set_titlebar(GTK_WINDOW(win), hb);
  filter = gtk_drop_down_new_from_strings((const char *[]){ "未完成", "今天与过期", "全部", NULL });
  gtk_widget_set_valign(filter, GTK_ALIGN_CENTER);
  gtk_header_bar_pack_end(GTK_HEADER_BAR(hb), filter);
  g_signal_connect(filter, "notify::selected", G_CALLBACK(on_filter_changed), NULL);

  GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_window_set_child(GTK_WINDOW(win), root);

  store = g_list_store_new(TODO_TYPE_ROW);
  GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
  g_signal_connect(factory, "setup", G_CALLBACK(setup_row), NULL);
  g_signal_connect(factory, "bind", G_CALLBACK(bind_row), NULL);
  GtkSelectionModel *sel = GTK_SELECTION_MODEL(gtk_no_selection_new(G_LIST_MODEL(store)));
  view = gtk_list_view_new(sel, factory);
  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(scroll, TRUE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);
  gtk_box_append(GTK_BOX(root), scroll);

  status = gtk_label_new("");
  gtk_label_set_xalign(GTK_LABEL(status), 0.0f);
  gtk_widget_set_margin_start(status, 14);
  gtk_widget_set_margin_top(status, 6);
  gtk_widget_set_margin_bottom(status, 6);
  gtk_widget_add_css_class(status, "due");
  gtk_box_append(GTK_BOX(root), status);

  GtkWidget *addbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_margin_start(addbox, 12);
  gtk_widget_set_margin_end(addbox, 12);
  gtk_widget_set_margin_bottom(addbox, 12);
  entry_title = gtk_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(entry_title), "添加待办，回车保存");
  gtk_widget_set_hexpand(entry_title, TRUE);
  entry_due = gtk_entry_new();
  gtk_entry_set_placeholder_text(GTK_ENTRY(entry_due), "日期 可空");
  gtk_widget_set_size_request(entry_due, 130, -1);
  gtk_widget_set_tooltip_text(entry_due, "支持 2026-11-28 / +3d / 今天 / 明天");
  GtkWidget *btn = gtk_button_new_with_label("添加");
  gtk_widget_add_css_class(btn, "suggested-action");
  g_signal_connect(entry_title, "activate", G_CALLBACK(on_add), NULL);
  g_signal_connect(entry_due, "activate", G_CALLBACK(on_add), NULL);
  g_signal_connect(btn, "clicked", G_CALLBACK(on_add), NULL);
  gtk_box_append(GTK_BOX(addbox), entry_title);
  gtk_box_append(GTK_BOX(addbox), entry_due);
  gtk_box_append(GTK_BOX(addbox), btn);
  gtk_box_append(GTK_BOX(root), addbox);

  GFile *f = g_file_new_for_path(tasks_path());
  monitor = g_file_monitor_file(f, G_FILE_MONITOR_NONE, NULL, NULL);
  if (monitor) g_signal_connect(monitor, "changed", G_CALLBACK(on_file_changed), NULL);
  g_object_unref(f);

  ui_reload();
  todo_tray_init(GTK_WINDOW(win));
  gtk_window_present(GTK_WINDOW(win));
  gtk_widget_grab_focus(entry_title);

  if (g_getenv("TODO_TRACE"))
    g_printerr("trace: 启动到窗口显示 %.2f ms（%u 行）\n",
               (double)(g_get_monotonic_time() - t_start) / 1000.0,
               g_list_model_get_n_items(G_LIST_MODEL(store)));

  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  g_main_loop_run(loop);
}

/* todo-gui 的入口：GUI 单独一个二进制，CLI 不链接 GTK */
/* ---------- 单实例（不用 D-Bus：strict snap 里占不了 well-known name） ---------- */

static char *inst_sock;
static int   listener = -1;

static gboolean on_second_instance(gint fd, GIOCondition cond, gpointer data) {
  (void)cond; (void)data;
  int cl = accept(fd, NULL, NULL);
  if (cl >= 0) {
    char b[16];
    if (read(cl, b, sizeof(b)) < 0) { /* 忽略 */ }
    close(cl);
  }
  if (win) {
    gtk_widget_set_visible(GTK_WIDGET(win), TRUE);
    gtk_window_present(GTK_WINDOW(win));
  }
  return G_SOURCE_CONTINUE;
}

/* TRUE = 本进程是主实例（负责开窗口 + 托盘）；FALSE = 已有实例，已请求它显示后应退出 */
static gboolean instance_acquire(void) {
  char *dir = g_path_get_dirname(tasks_path());
  inst_sock = g_build_filename(dir, "ui.sock", NULL);
  g_free(dir);

  struct sockaddr_un sa = { .sun_family = AF_UNIX };
  g_strlcpy(sa.sun_path, inst_sock, sizeof(sa.sun_path));

  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd >= 0) {
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0) {
      if (write(fd, "show\n", 5) < 0) { /* 忽略 */ }
      close(fd);
      return FALSE;
    }
    close(fd);
  }
  unlink(inst_sock);
  listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (listener < 0 ||
      bind(listener, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
      listen(listener, 4) != 0) {
    /* 极端情况下宁可多开一个窗口，也别让应用起不来 */
    return TRUE;
  }
  g_unix_fd_add(listener, G_IO_IN, on_second_instance, NULL);
  return TRUE;
}

int main(int argc, char **argv) {
  (void)argc; (void)argv;
  /* Wayland 的 xdg_toplevel app_id 取自 prgname（没有 GtkApplication 时），
   * 必须等于 desktop 文件名，否则坞里显示 "GTK Application" + 通用图标 */
  g_set_prgname("io.github.suveng.todo");
  gtk_window_set_default_icon_name("io.github.suveng.todo");
  if (!instance_acquire()) return 0;   /* 已有实例：让它把窗口叫到前面，然后退出 */
  t_start = g_get_monotonic_time();
  ui_run();
  return 0;
}
