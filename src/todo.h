/* todo.h — 待办数据模型（TSV 存储，CLI 与 GUI 共用） */
#pragma once

#include <glib.h>

typedef struct {
  int      id;
  gboolean done;
  char    *title;
  char    *due;      /* "YYYY-MM-DD" 或 NULL */
  gint64   created;  /* unix 秒 */
  int      days;     /* 距今天数（加载时算一次，负数=过期）；无到期日 = 很大 */
} Task;

typedef struct {
  Task *v;
  int   n, cap;
} Tasks;

const char *tasks_path(void);          /* $XDG_DATA_HOME/todo/tasks.tsv */
void        tasks_load(Tasks *t);
gboolean    tasks_save(const Tasks *t);

int         tasks_add(Tasks *t, const char *title, const char *due);
gboolean    tasks_set_done(Tasks *t, int id, gboolean done);
gboolean    tasks_remove(Tasks *t, int id);
void        tasks_free(Tasks *t);

/* 日期：接受 2026-11-28 / +3d / 今天 / 明天 / 后天 -> "YYYY-MM-DD" */
char       *date_parse(const char *s);
int         date_days_from_today(const char *due);   /* 负数=过期 */
void        tasks_refresh_days(Tasks *t);           /* 加载/新增后调用一次 */

/* 排序：过期在前，其次按到期日，已完成的沉底 */
void        tasks_sort(Tasks *t);
