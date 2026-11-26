/* store.c — 待办读写
 *
 * 存储：$XDG_DATA_HOME/todo/tasks.tsv，一行一条，字段用 TAB 分隔：
 *   id  done(0/1)  due(YYYY-MM-DD 或空)  created(unix)  title
 * title 里的 \\ / TAB / 换行做转义，保证 agent 用 awk/sed 也能读。
 * 写盘走「临时文件 + rename」，避免 agent 与 GUI 同时写坏文件。
 */
#include "todo.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>
#include <time.h>

const char *tasks_path(void) {
  static char *p;
  if (!p) {
    /* snap 的 home 接口不给点目录（~/.local 被禁），所以 snap 版放 snap 自己的数据目录；
     * 三种入口（CLI/GUI/MCP）都在同一个 snap 里，路径一致。 */
    const char *snap_common = g_getenv("SNAP_USER_COMMON");
    if (snap_common && *snap_common) {
      g_mkdir_with_parents(snap_common, 0700);
      p = g_build_filename(snap_common, "tasks.tsv", NULL);
    } else {
      char *dir = g_build_filename(g_get_user_data_dir(), "todo", NULL);
      g_mkdir_with_parents(dir, 0700);
      p = g_build_filename(dir, "tasks.tsv", NULL);
      g_free(dir);
    }
  }
  return p;
}

/* ---- 转义 ---- */

static void append_escaped(GString *out, const char *s) {
  for (const char *p = s; *p; p++) {
    if (*p == '\\') g_string_append(out, "\\\\");
    else if (*p == '\t') g_string_append(out, "\\t");
    else if (*p == '\n') g_string_append(out, "\\n");
    else g_string_append_c(out, *p);
  }
}

static char *unescape(const char *s) {
  GString *out = g_string_sized_new(strlen(s) + 1);
  for (const char *p = s; *p; p++) {
    if (*p == '\\' && p[1]) {
      p++;
      if (*p == 't') g_string_append_c(out, '\t');
      else if (*p == 'n') g_string_append_c(out, '\n');
      else g_string_append_c(out, *p);
    } else {
      g_string_append_c(out, *p);
    }
  }
  return g_string_free(out, FALSE);
}

/* ---- 读写 ---- */

void tasks_free(Tasks *t) {
  for (int i = 0; i < t->n; i++) { g_free(t->v[i].title); g_free(t->v[i].due); }
  g_free(t->v);
  t->v = NULL;
  t->n = t->cap = 0;
}

static void push(Tasks *t, Task task) {
  if (t->n == t->cap) {
    t->cap = t->cap ? t->cap * 2 : 32;
    t->v = g_realloc(t->v, sizeof(Task) * (gsize)t->cap);
  }
  t->v[t->n++] = task;
}

void tasks_load(Tasks *t) {
  tasks_free(t);
  char *data = NULL;
  if (!g_file_get_contents(tasks_path(), &data, NULL, NULL)) return;
  char **lines = g_strsplit(data, "\n", -1);
  for (char **l = lines; *l; l++) {
    if (!**l) continue;
    char **f = g_strsplit(*l, "\t", 5);
    if (g_strv_length(f) < 5) { g_strfreev(f); continue; }
    Task task = {
      .id = atoi(f[0]),
      .done = atoi(f[1]) != 0,
      .due = *f[2] ? g_strdup(f[2]) : NULL,
      .created = (gint64)g_ascii_strtoll(f[3], NULL, 10),
      .title = unescape(f[4]),
    };
    task.days = date_days_from_today(task.due);
    push(t, task);
    g_strfreev(f);
  }
  g_strfreev(lines);
  g_free(data);
}

gboolean tasks_save(const Tasks *t) {
  GString *out = g_string_new(NULL);
  for (int i = 0; i < t->n; i++) {
    const Task *k = &t->v[i];
    g_string_append_printf(out, "%d\t%d\t%s\t%" G_GINT64_FORMAT "\t", k->id,
                           k->done ? 1 : 0, k->due ? k->due : "", k->created);
    append_escaped(out, k->title);
    g_string_append_c(out, '\n');
  }
  char *tmp = g_strconcat(tasks_path(), ".tmp", NULL);
  gboolean ok = g_file_set_contents(tmp, out->str, (gssize)out->len, NULL);
  if (ok) ok = g_rename(tmp, tasks_path()) == 0;
  g_free(tmp);
  g_string_free(out, TRUE);
  return ok;
}

/* ---- 增删改 ---- */

int tasks_add(Tasks *t, const char *title, const char *due) {
  int maxid = 0;
  for (int i = 0; i < t->n; i++) if (t->v[i].id > maxid) maxid = t->v[i].id;
  Task task = {
    .id = maxid + 1,
    .done = FALSE,
    .title = g_strdup(title),
    .due = due && *due ? g_strdup(due) : NULL,
    .created = (gint64)time(NULL),
  };
  task.days = date_days_from_today(task.due);
  push(t, task);
  return task.id;
}

gboolean tasks_set_done(Tasks *t, int id, gboolean done) {
  for (int i = 0; i < t->n; i++)
    if (t->v[i].id == id) { t->v[i].done = done; return TRUE; }
  return FALSE;
}

gboolean tasks_remove(Tasks *t, int id) {
  for (int i = 0; i < t->n; i++) {
    if (t->v[i].id == id) {
      g_free(t->v[i].title);
      g_free(t->v[i].due);
      memmove(&t->v[i], &t->v[i + 1], sizeof(Task) * (gsize)(t->n - i - 1));
      t->n--;
      return TRUE;
    }
  }
  return FALSE;
}

/* ---- 日期 ---- */

static void today_str(char out[11]) {
  GDateTime *now = g_date_time_new_now_local();
  g_snprintf(out, 11, "%04d-%02d-%02d", g_date_time_get_year(now),
             g_date_time_get_month(now), g_date_time_get_day_of_month(now));
  g_date_time_unref(now);
}

/* 内部实现：s 已是去掉首尾空白的可写副本 */
static char *date_parse_trimmed(const char *s) {

  if (strcmp(s, "今天") == 0 || strcmp(s, "today") == 0) {
    char b[11]; today_str(b); return g_strdup(b);
  }
  int plus = 0;
  if (strcmp(s, "明天") == 0 || strcmp(s, "tomorrow") == 0) plus = 1;
  else if (strcmp(s, "后天") == 0) plus = 2;
  else if (s[0] == '+' && s[1]) plus = atoi(s + 1);

  if (plus > 0 || (s[0] == '+' && s[1])) {
    if (plus < 0) return NULL;
    GDateTime *now = g_date_time_new_now_local();
    GDateTime *d = g_date_time_add_days(now, plus);
    char *out = g_strdup_printf("%04d-%02d-%02d", g_date_time_get_year(d),
                                g_date_time_get_month(d), g_date_time_get_day_of_month(d));
    g_date_time_unref(d);
    g_date_time_unref(now);
    return out;
  }

  /* 2026-11-28 或 11-28（补当前年） */
  int y = 0, m = 0, d = 0;
  if (sscanf(s, "%d-%d-%d", &y, &m, &d) == 3) {
    if (y < 100) y += 2000;
  } else if (sscanf(s, "%d-%d", &m, &d) == 2) {
    char b[11];
    today_str(b);
    y = atoi(b);
  } else {
    return NULL;
  }
  if (m < 1 || m > 12 || d < 1 || d > 31) return NULL;
  return g_strdup_printf("%04d-%02d-%02d", y, m, d);
}

/* 对外接口：绝不修改调用者的字符串（可能来自只读字面量） */
char *date_parse(const char *s) {
  if (!s || !*s) return NULL;
  char *copy = g_strdup(s);
  g_strstrip(copy);
  char *out = *copy ? date_parse_trimmed(copy) : NULL;
  g_free(copy);
  return out;
}

int date_days_from_today(const char *due) {
  if (!due || !*due) return INT_MAX / 2;
  int y = 0, m = 0, d = 0;
  if (sscanf(due, "%d-%d-%d", &y, &m, &d) != 3) return INT_MAX / 2;
  GDateTime *t = g_date_time_new_local(y, m, d, 12, 0, 0);
  if (!t) return INT_MAX / 2;
  GDateTime *now = g_date_time_new_now_local();
  GDateTime *mid = g_date_time_new_local(g_date_time_get_year(now),
                                         g_date_time_get_month(now),
                                         g_date_time_get_day_of_month(now), 12, 0, 0);
  /* g_date_time_difference 返回微秒 */
  int days = (int)(g_date_time_difference(t, mid) / G_TIME_SPAN_DAY);
  g_date_time_unref(t);
  g_date_time_unref(mid);
  g_date_time_unref(now);
  return days;
}

void tasks_refresh_days(Tasks *t) {
  for (int i = 0; i < t->n; i++) t->v[i].days = date_days_from_today(t->v[i].due);
}

/* 比较只用缓存的 days，不再每条比较都造 GDateTime（2000 条时是大头） */
static int cmp(const void *a, const void *b) {
  const Task *x = a, *y = b;
  if (x->done != y->done) return x->done ? 1 : -1;
  if (x->days != y->days) return x->days < y->days ? -1 : 1;
  if (x->created != y->created) return x->created > y->created ? -1 : 1;
  return x->id < y->id ? -1 : 1;
}

void tasks_sort(Tasks *t) {
  if (t->n > 1) qsort(t->v, (gsize)t->n, sizeof(Task), cmp);
}
