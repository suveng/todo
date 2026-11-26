/* main.c — 待办 CLI（agent 友好）与 GUI 入口
 *
 * 所有子命令都可加 --json，输出给 MCP/脚本消费：
 *   todo add "支持拼音搜索的 MCP" --due +3d
 *   todo list --json
 *   todo remind --json        # 过期 + 今天 + 未来 7 天
 */
#include "todo.h"

#include <locale.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void mcp_serve(void);   /* src/mcp.c：原生 MCP 服务器 */

/* GUI 是独立二进制（todo-gui），CLI 不链接 GTK：`todo list` 启动才 2~3 ms */
static void exec_gui(void) {
  char *self = g_file_read_link("/proc/self/exe", NULL);
  char *dir = self ? g_path_get_dirname(self) : NULL;
  char *cand = dir ? g_build_filename(dir, "todo-gui", NULL) : NULL;
  char *argv[2] = { NULL, NULL };
  if (cand && g_file_test(cand, G_FILE_TEST_IS_EXECUTABLE)) {
    argv[0] = cand;
    execv(cand, argv);
  }
  argv[0] = (char *)"todo-gui";
  execvp("todo-gui", argv);
  fprintf(stderr, "找不到 todo-gui（先 meson install 或 ninja -C build）\n");
  exit(1);
}

#define VERSION "0.1.0"

static void json_escape(GString *o, const char *s) {
  for (const char *p = s; *p; p++) {
    switch (*p) {
      case '"': g_string_append(o, "\\\""); break;
      case '\\': g_string_append(o, "\\\\"); break;
      case '\n': g_string_append(o, "\\n"); break;
      case '\t': g_string_append(o, "\\t"); break;
      default: g_string_append_c(o, *p);
    }
  }
}

static void task_json(GString *o, const Task *t) {
  g_string_append_printf(o, "{\"id\":%d,\"done\":%s,\"title\":\"", t->id,
                         t->done ? "true" : "false");
  json_escape(o, t->title);
  g_string_append(o, "\",\"due\":");
  if (t->due) {
    g_string_append(o, "\"");
    json_escape(o, t->due);
    g_string_append_printf(o, "\",\"days\":%d", date_days_from_today(t->due));
  } else {
    g_string_append(o, "null,\"days\":null");
  }
  g_string_append_printf(o, ",\"created\":%" G_GINT64_FORMAT "}", t->created);
}

typedef struct { int open, overdue, today, upcoming; } Summary;

static void summarize(const Tasks *t, Summary *s) {
  memset(s, 0, sizeof(*s));
  for (int i = 0; i < t->n; i++) {
    if (t->v[i].done) continue;
    s->open++;
    int d = date_days_from_today(t->v[i].due);
    if (d < 0) s->overdue++;
    else if (d == 0) s->today++;
    else if (d <= 7) s->upcoming++;
  }
}

/* 压测：内存里造 N 条，量「生成 / 排序 / 序列化」三段耗时（不碰真实数据文件） */
static int cmd_bench(int n) {
  if (n < 100) n = 100;
  Tasks t = {0};
  char *due = date_parse("+3d");
  char *today = date_parse("今天");

  gint64 t0 = g_get_monotonic_time();
  for (int i = 0; i < n; i++) {
    char *title = g_strdup_printf("压测任务 %d：带一些比较长的标题用于测试排序与渲染", i);
    tasks_add(&t, title, (i % 7 == 0) ? today : due);
    g_free(title);
  }
  gint64 t1 = g_get_monotonic_time();
  tasks_sort(&t);
  gint64 t2 = g_get_monotonic_time();

  GString *o = g_string_new("{\"tasks\":[");
  for (int i = 0; i < t.n; i++) {
    if (i) g_string_append_c(o, ',');
    g_string_append_printf(o, "{\"id\":%d,\"done\":%s,\"title\":\"", t.v[i].id,
                           t.v[i].done ? "true" : "false");
    json_escape(o, t.v[i].title);
    g_string_append(o, "\",\"due\":null,\"days\":null}");
  }
  g_string_append(o, "]}");
  gint64 t3 = g_get_monotonic_time();

  gint64 t4 = g_get_monotonic_time();
  Tasks loaded = {0};
  tasks_load(&loaded);
  tasks_sort(&loaded);
  gint64 t5 = g_get_monotonic_time();

  printf("N=%d\n", n);
  printf("  生成      : %6.2f ms  (%.2f µs/条)\n", (double)(t1 - t0) / 1000,
         (double)(t1 - t0) / n);
  printf("  排序      : %6.2f ms  (%.2f µs/条)\n", (double)(t2 - t1) / 1000,
         (double)(t2 - t1) / n);
  printf("  序列化JSON: %6.2f ms  (%.2f µs/条, %zu KB)\n", (double)(t3 - t2) / 1000,
         (double)(t3 - t2) / n, o->len / 1024);
  printf("  读真实文件: %6.2f ms  (%d 条)\n", (double)(t5 - t4) / 1000, loaded.n);
  g_string_free(o, TRUE);
  g_free(due);
  g_free(today);
  tasks_free(&t);
  tasks_free(&loaded);
  return 0;
}

static int cmd_list(Tasks *t, gboolean all, gboolean json) {
  tasks_load(t);
  tasks_sort(t);
  GString *o = g_string_new("{");
  Summary s;
  summarize(t, &s);
  g_string_append_printf(o,
    "\"summary\":{\"open\":%d,\"overdue\":%d,\"today\":%d,\"upcoming\":%d},\"tasks\":[",
    s.open, s.overdue, s.today, s.upcoming);
  if (json) {
    gboolean first = TRUE;
    for (int i = 0; i < t->n; i++) {
      if (!all && t->v[i].done) continue;
      if (!first) g_string_append_c(o, ',');
      first = FALSE;
      task_json(o, &t->v[i]);
    }
    g_string_append(o, "]}");
    printf("%s\n", o->str);
    g_string_free(o, TRUE);
    return 0;
  }
  g_string_free(o, TRUE);
  if (t->n == 0) { printf("（没有待办）\n"); return 0; }
  for (int i = 0; i < t->n; i++) {
    Task *k = &t->v[i];
    if (!all && k->done) continue;
    char due[64] = "";
    if (k->due) {
      int d = date_days_from_today(k->due);
      if (d < 0) g_snprintf(due, sizeof(due), "  [过期 %d 天: %s]", -d, k->due);
      else if (d == 0) g_snprintf(due, sizeof(due), "  [今天]");
      else if (d == 1) g_snprintf(due, sizeof(due), "  [明天]");
      else g_snprintf(due, sizeof(due), "  [%s, %d 天后]", k->due, d);
    }
    printf("%s %3d. %s%s\n", k->done ? "✓" : " ", k->id, k->title, due);
  }
  printf("\n%d 项未完成 · %d 项过期 · %d 项今天到期\n", s.open, s.overdue, s.today);
  return 0;
}

static int cmd_remind(Tasks *t, gboolean json) {
  tasks_load(t);
  tasks_sort(t);
  int n_over = 0, n_today = 0, n_soon = 0;
  for (int i = 0; i < t->n; i++) {
    if (t->v[i].done || !t->v[i].due) continue;
    int d = date_days_from_today(t->v[i].due);
    if (d < 0) n_over++;
    else if (d == 0) n_today++;
    else if (d <= 7) n_soon++;
  }
  if (json) {
    GString *o = g_string_new("{\"overdue\":[");
    gboolean first = TRUE;
    for (int i = 0; i < t->n; i++) {
      Task *k = &t->v[i];
      if (k->done || !k->due || date_days_from_today(k->due) >= 0) continue;
      if (!first) g_string_append_c(o, ',');
      first = FALSE; task_json(o, k);
    }
    g_string_append(o, "],\"today\":[");
    first = TRUE;
    for (int i = 0; i < t->n; i++) {
      Task *k = &t->v[i];
      if (k->done || !k->due || date_days_from_today(k->due) != 0) continue;
      if (!first) g_string_append_c(o, ',');
      first = FALSE; task_json(o, k);
    }
    g_string_append(o, "],\"upcoming\":[");
    first = TRUE;
    for (int i = 0; i < t->n; i++) {
      Task *k = &t->v[i];
      int d = k->due ? date_days_from_today(k->due) : 999;
      if (k->done || !k->due || d <= 0 || d > 7) continue;
      if (!first) g_string_append_c(o, ',');
      first = FALSE; task_json(o, k);
    }
    g_string_append_printf(o, "],\"counts\":{\"overdue\":%d,\"today\":%d,\"upcoming\":%d}}",
                           n_over, n_today, n_soon);
    printf("%s\n", o->str);
    g_string_free(o, TRUE);
    return 0;
  }
  if (!n_over && !n_today && !n_soon) { printf("没有到期或临期的待办。\n"); return 0; }
  if (n_over) printf("⚠️  已过期 %d 项：\n", n_over);
  for (int i = 0; i < t->n; i++) {
    Task *k = &t->v[i];
    if (k->done || !k->due || date_days_from_today(k->due) >= 0) continue;
    printf("   %3d. %s  (%s, 过期 %d 天)\n", k->id, k->title, k->due,
           -date_days_from_today(k->due));
  }
  if (n_today) printf("📅 今天到期 %d 项：\n", n_today);
  for (int i = 0; i < t->n; i++) {
    Task *k = &t->v[i];
    if (k->done || !k->due || date_days_from_today(k->due) != 0) continue;
    printf("   %3d. %s\n", k->id, k->title);
  }
  if (n_soon) printf("⏳ 7 天内 %d 项：\n", n_soon);
  for (int i = 0; i < t->n; i++) {
    Task *k = &t->v[i];
    int d = k->due ? date_days_from_today(k->due) : 999;
    if (k->done || !k->due || d <= 0 || d > 7) continue;
    printf("   %3d. %s  (%s, %d 天后)\n", k->id, k->title, k->due, d);
  }
  return 0;
}

static void usage(void) {
  printf("待办 todo " VERSION " — 极简待办（GTK4 + CLI，MCP 可调）\n\n");
  printf("  todo                              打开窗口\n");
  printf("  todo add \"标题\" [--due 日期]      新增（日期支持 2026-11-28 / +3d / 今天 / 明天）\n");
  printf("  todo list [--all] [--json]        列表\n");
  printf("  todo done <id...>                 标记完成\n");
  printf("  todo undone <id...>               取消完成\n");
  printf("  todo rm <id...>                   删除\n");
  printf("  todo remind [--json]              过期/今天/7 天内\n");
  printf("  todo mcp                          原生 MCP 服务器（stdio，给 pi/agent 用）\n");
  printf("  todo bench [N]                    压测：生成/排序/序列化耗时\n");
  printf("  todo --version | --help\n");
}

int main(int argc, char **argv) {
  setlocale(LC_ALL, "");
  Tasks tasks = {0};
  gboolean json = FALSE, all = FALSE;
  const char *due = NULL;

  /* 先摘掉通用开关，剩下的是位置参数 */
  char **pos = g_new0(char *, (gsize)argc + 1);
  int np = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--json") == 0) json = TRUE;
    else if (strcmp(argv[i], "--all") == 0) all = TRUE;
    else if (strcmp(argv[i], "--due") == 0 && i + 1 < argc) due = argv[++i];
    else if (strcmp(argv[i], "--version") == 0) { printf("todo " VERSION "\n"); return 0; }
    else if (strcmp(argv[i], "--help") == 0) { usage(); return 0; }
    else pos[np++] = argv[i];
  }

  if (np == 0 || strcmp(pos[0], "gui") == 0) {
    tasks_free(&tasks);
    g_free(pos);
    exec_gui();
  }

  const char *cmd = pos[0];
  int rc = 0;

  if (strcmp(cmd, "list") == 0) {
    rc = cmd_list(&tasks, all, json);
  } else if (strcmp(cmd, "add") == 0) {
    if (np < 2) { fprintf(stderr, "用法: todo add \"标题\" [--due 日期]\n"); return 2; }
    tasks_load(&tasks);
    char *d = date_parse(due ? due : g_getenv("TODO_DUE"));
    int id = tasks_add(&tasks, pos[1], d);
    tasks_save(&tasks);
    if (json) printf("{\"added\":%d,\"due\":\"%s\"}\n", id, d ? d : "");
    else printf("已添加 #%d%s%s\n", id, d ? "，到期 " : "", d ? d : "");
    g_free(d);
  } else if (strcmp(cmd, "done") == 0 || strcmp(cmd, "undone") == 0 ||
             strcmp(cmd, "rm") == 0) {
    if (np < 2) { fprintf(stderr, "用法: todo %s <id...>\n", cmd); return 2; }
    tasks_load(&tasks);
    for (int i = 1; i < np; i++) {
      int id = atoi(pos[i]);
      if (strcmp(cmd, "rm") == 0) tasks_remove(&tasks, id);
      else tasks_set_done(&tasks, id, strcmp(cmd, "done") == 0);
    }
    tasks_save(&tasks);
    printf(json ? "{\"ok\":true}\n" : "ok\n");
  } else if (strcmp(cmd, "mcp") == 0) {
    mcp_serve();
  } else if (strcmp(cmd, "bench") == 0) {
    rc = cmd_bench(np > 1 ? atoi(pos[1]) : 2000);
  } else if (strcmp(cmd, "remind") == 0) {
    rc = cmd_remind(&tasks, json);
  } else {
    fprintf(stderr, "未知子命令: %s（--help 看用法）\n", cmd);
    rc = 2;
  }

  tasks_free(&tasks);
  g_free(pos);
  return rc;
}
