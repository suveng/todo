/* mcp.c — 原生 MCP 服务器（stdio，JSON-RPC 2.0，每行一条消息）
 *
 * 不依赖 Python/Node：自带一个只认本协议需要子集的小 JSON 读取器，
 * 应答直接用 GString 拼（内容都是我们自己的字段，转义函数见下）。
 *
 * 用法：`todo mcp`，然后由 pi 通过 ~/.pi/agent/mcp.json（或 .pi/mcp.json）连接：
 *   pi mcp add todo -- todo mcp
 */
#include "todo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- 极简 JSON 读取 ---------------- */

typedef struct { const char *p, *end; } JP;

static void skip_ws(JP *j) {
  while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r'))
    j->p++;
}

static gboolean expect(JP *j, char c) {
  skip_ws(j);
  if (j->p < j->end && *j->p == c) { j->p++; return TRUE; }
  return FALSE;
}

static void utf8_append(GString *o, guint cp) {
  if (cp < 0x80) g_string_append_c(o, (char)cp);
  else if (cp < 0x800) {
    g_string_append_c(o, (char)(0xC0 | (cp >> 6)));
    g_string_append_c(o, (char)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    g_string_append_c(o, (char)(0xE0 | (cp >> 12)));
    g_string_append_c(o, (char)(0x80 | ((cp >> 6) & 0x3F)));
    g_string_append_c(o, (char)(0x80 | (cp & 0x3F)));
  } else {
    g_string_append_c(o, (char)(0xF0 | (cp >> 18)));
    g_string_append_c(o, (char)(0x80 | ((cp >> 12) & 0x3F)));
    g_string_append_c(o, (char)(0x80 | ((cp >> 6) & 0x3F)));
    g_string_append_c(o, (char)(0x80 | (cp & 0x3F)));
  }
}

static gboolean parse_string(JP *j, char **out) {
  skip_ws(j);
  if (j->p >= j->end || *j->p != '"') return FALSE;
  j->p++;
  GString *o = g_string_new(NULL);
  while (j->p < j->end && *j->p != '"') {
    if (*j->p == '\\' && j->p + 1 < j->end) {
      j->p++;
      char c = *j->p++;
      switch (c) {
        case 'n': g_string_append_c(o, '\n'); break;
        case 't': g_string_append_c(o, '\t'); break;
        case 'r': g_string_append_c(o, '\r'); break;
        case 'b': g_string_append_c(o, '\b'); break;
        case 'f': g_string_append_c(o, '\f'); break;
        case 'u': {
          if (j->p + 4 > j->end) { g_string_free(o, TRUE); return FALSE; }
          char hex[5] = { j->p[0], j->p[1], j->p[2], j->p[3], 0 };
          j->p += 4;
          utf8_append(o, (guint)g_ascii_strtoull(hex, NULL, 16));
          break;
        }
        default: g_string_append_c(o, c);
      }
    } else {
      g_string_append_c(o, *j->p++);
    }
  }
  if (j->p >= j->end) { g_string_free(o, TRUE); return FALSE; }
  j->p++; /* 结束引号 */
  if (out) *out = g_string_free(o, FALSE);
  else g_string_free(o, TRUE);
  return TRUE;
}

static gboolean skip_value(JP *j);

static gboolean skip_object(JP *j) {
  if (!expect(j, '{')) return FALSE;
  skip_ws(j);
  if (j->p < j->end && *j->p == '}') { j->p++; return TRUE; }
  for (;;) {
    if (!parse_string(j, NULL)) return FALSE;
    if (!expect(j, ':')) return FALSE;
    if (!skip_value(j)) return FALSE;
    skip_ws(j);
    if (j->p < j->end && *j->p == ',') { j->p++; continue; }
    return expect(j, '}');
  }
}

static gboolean skip_array(JP *j) {
  if (!expect(j, '[')) return FALSE;
  skip_ws(j);
  if (j->p < j->end && *j->p == ']') { j->p++; return TRUE; }
  for (;;) {
    if (!skip_value(j)) return FALSE;
    skip_ws(j);
    if (j->p < j->end && *j->p == ',') { j->p++; continue; }
    return expect(j, ']');
  }
}

static gboolean skip_value(JP *j) {
  skip_ws(j);
  if (j->p >= j->end) return FALSE;
  switch (*j->p) {
    case '{': return skip_object(j);
    case '[': return skip_array(j);
    case '"': return parse_string(j, NULL);
    default: {
      const char *start = j->p;
      while (j->p < j->end && !strchr(",}] \t\r\n", *j->p)) j->p++;
      return j->p > start;
    }
  }
}

/* 在当前对象里找 key，找到则 out 指向该值开头 */
static gboolean obj_find(JP *j, const char *key, JP *out) {
  JP it = *j;
  if (!expect(&it, '{')) return FALSE;
  skip_ws(&it);
  if (it.p < it.end && *it.p == '}') return FALSE;
  for (;;) {
    char *k = NULL;
    if (!parse_string(&it, &k)) return FALSE;
    gboolean match = strcmp(k, key) == 0;
    g_free(k);
    if (!expect(&it, ':')) return FALSE;
    skip_ws(&it);
    if (match) { *out = it; return TRUE; }
    if (!skip_value(&it)) return FALSE;
    skip_ws(&it);
    if (it.p < it.end && *it.p == ',') { it.p++; continue; }
    return FALSE;
  }
}

/* ---------------- 输出 ---------------- */

static void jesc(GString *o, const char *s) {
  if (!s) return;
  for (const char *p = s; *p; p++) {
    unsigned char c = (unsigned char)*p;
    switch (c) {
      case '"': g_string_append(o, "\\\""); break;
      case '\\': g_string_append(o, "\\\\"); break;
      case '\n': g_string_append(o, "\\n"); break;
      case '\t': g_string_append(o, "\\t"); break;
      default:
        if (c < 0x20) g_string_append_printf(o, "\\u%04x", c);
        else g_string_append_c(o, (char)c);
    }
  }
}

static void task_json(GString *o, const Task *t) {
  g_string_append_printf(o, "{\"id\":%d,\"done\":%s,\"title\":\"", t->id,
                         t->done ? "true" : "false");
  jesc(o, t->title);
  g_string_append(o, "\",\"due\":");
  if (t->due) {
    g_string_append_c(o, '"');
    jesc(o, t->due);
    g_string_append_printf(o, "\",\"days\":%d", t->days);
  } else {
    g_string_append(o, "null,\"days\":null");
  }
  g_string_append_printf(o, ",\"created\":%" G_GINT64_FORMAT "}", t->created);
}

static void out_line(const char *json) {
  fputs(json, stdout);
  fputc('\n', stdout);
  fflush(stdout);
}

static void reply_ok(const char *id, const char *result_json) {
  GString *o = g_string_new("{\"jsonrpc\":\"2.0\",\"id\":");
  g_string_append(o, id ? id : "null");
  g_string_append(o, ",\"result\":");
  g_string_append(o, result_json);
  g_string_append_c(o, '}');
  out_line(o->str);
  g_string_free(o, TRUE);
}

static void reply_error(const char *id, int code, const char *msg) {
  GString *o = g_string_new("{\"jsonrpc\":\"2.0\",\"id\":");
  g_string_append(o, id ? id : "null");
  g_string_append_printf(o, ",\"error\":{\"code\":%d,\"message\":\"", code);
  jesc(o, msg);
  g_string_append(o, "\"}}");
  out_line(o->str);
  g_string_free(o, TRUE);
}

static void reply_tool(const char *id, const char *text, gboolean is_error) {
  GString *o = g_string_new("{\"jsonrpc\":\"2.0\",\"id\":");
  g_string_append(o, id ? id : "null");
  g_string_append(o, ",\"result\":{\"content\":[{\"type\":\"text\",\"text\":\"");
  jesc(o, text);
  g_string_append_printf(o, "\"}],\"isError\":%s}}", is_error ? "true" : "false");
  out_line(o->str);
  g_string_free(o, TRUE);
}

/* ---------------- 工具定义 ---------------- */

static const char tools_json[] =
  "{\"tools\":["
  "{\"name\":\"todo_list\",\"description\":\"列出待办（默认只返回未完成项）。\","
  "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
  "\"include_done\":{\"type\":\"boolean\",\"description\":\"是否包含已完成项\"},"
  "\"due\":{\"type\":\"string\",\"enum\":[\"all\",\"overdue\",\"today\",\"soon\"],"
  "\"description\":\"按到期过滤：all/overdue/today/soon(7天内)\"}}}},"
  "{\"name\":\"todo_add\",\"description\":\"新增待办；due 支持 YYYY-MM-DD / +3d / 今天 / 明天 / 后天。\","
  "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
  "\"title\":{\"type\":\"string\",\"description\":\"待办内容\"},"
  "\"due\":{\"type\":\"string\",\"description\":\"到期日，可空\"}},\"required\":[\"title\"]}},"
  "{\"name\":\"todo_complete\",\"description\":\"把某条待办标记为完成。\","
  "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"}},\"required\":[\"id\"]}},"
  "{\"name\":\"todo_remove\",\"description\":\"删除某条待办。\","
  "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"integer\"}},\"required\":[\"id\"]}},"
  "{\"name\":\"todo_remind\",\"description\":\"到期提醒：过期 / 今天 / 7 天内。会话开始时调用。\","
  "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}"
  "]}";

/* ---------------- 工具实现 ---------------- */

static void emit_tasks(GString *o, const Tasks *t, int filter) {
  /* filter: 0=未完成, 1=过期, 2=今天, 3=7天内 */
  gboolean first = TRUE;
  for (int i = 0; i < t->n; i++) {
    const Task *k = &t->v[i];
    if (filter == 0 && k->done) continue;
    if (filter != 0) {
      if (k->done || !k->due) continue;
      if (filter == 1 && k->days >= 0) continue;
      if (filter == 2 && k->days != 0) continue;
      if (filter == 3 && (k->days <= 0 || k->days > 7)) continue;
    }
    if (!first) g_string_append_c(o, ',');
    first = FALSE;
    task_json(o, k);
  }
}

static void tool_list(const char *id, gboolean include_done, int filter) {
  Tasks t = {0};
  tasks_load(&t);
  tasks_sort(&t);
  int open = 0, overdue = 0, today = 0, soon = 0;
  for (int i = 0; i < t.n; i++) {
    if (t.v[i].done) continue;
    open++;
    if (t.v[i].due) {
      if (t.v[i].days < 0) overdue++;
      else if (t.v[i].days == 0) today++;
      else if (t.v[i].days <= 7) soon++;
    }
  }
  GString *o = g_string_new("{\"summary\":{\"open\":");
  g_string_append_printf(o, "%d,\"overdue\":%d,\"today\":%d,\"upcoming\":%d},\"tasks\":[",
                         open, overdue, today, soon);
  if (include_done) {
    gboolean first = TRUE;
    for (int i = 0; i < t.n; i++) {
      if (!first) g_string_append_c(o, ',');
      first = FALSE;
      task_json(o, &t.v[i]);
    }
  } else {
    emit_tasks(o, &t, filter == 0 ? 0 : filter);
  }
  g_string_append(o, "]}");
  reply_tool(id, o->str, FALSE);
  g_string_free(o, TRUE);
  tasks_free(&t);
}

static void tool_add(const char *id, const char *title, const char *due_raw) {
  if (!title || !*title) { reply_tool(id, "title 不能为空", TRUE); return; }
  Tasks t = {0};
  tasks_load(&t);
  char *due = date_parse(due_raw);
  int nid = tasks_add(&t, title, due);
  tasks_save(&t);
  GString *o = g_string_new("{\"added\":");
  g_string_append_printf(o, "%d,\"due\":", nid);
  if (due) { g_string_append_c(o, '"'); jesc(o, due); g_string_append_c(o, '"'); }
  else g_string_append(o, "null");
  g_string_append_c(o, '}');
  reply_tool(id, o->str, FALSE);
  g_string_free(o, TRUE);
  g_free(due);
  tasks_free(&t);
}

static void tool_done_rm(const char *id, gint t_id, gboolean remove) {
  Tasks t = {0};
  tasks_load(&t);
  gboolean found = remove ? tasks_remove(&t, (int)t_id) : tasks_set_done(&t, (int)t_id, TRUE);
  tasks_save(&t);
  char buf[64];
  g_snprintf(buf, sizeof(buf), "{\"ok\":%s,\"id\":%d}", found ? "true" : "false", (int)t_id);
  reply_tool(id, buf, !found);
  tasks_free(&t);
}

static void tool_remind(const char *id) {
  Tasks t = {0};
  tasks_load(&t);
  tasks_sort(&t);
  int overdue = 0, today = 0, soon = 0;
  for (int i = 0; i < t.n; i++) {
    if (t.v[i].done || !t.v[i].due) continue;
    if (t.v[i].days < 0) overdue++;
    else if (t.v[i].days == 0) today++;
    else if (t.v[i].days <= 7) soon++;
  }
  GString *o = g_string_new("{\"counts\":{");
  g_string_append_printf(o, "\"overdue\":%d,\"today\":%d,\"upcoming\":%d},\"overdue\":[",
                         overdue, today, soon);
  emit_tasks(o, &t, 1);
  g_string_append(o, "],\"today\":[");
  emit_tasks(o, &t, 2);
  g_string_append(o, "],\"upcoming\":[");
  emit_tasks(o, &t, 3);
  g_string_append(o, "]}");
  if (!overdue && !today && !soon) {
    GString *m = g_string_new("没有到期或临期的待办。 ");
    g_string_append(m, o->str);
    reply_tool(id, m->str, FALSE);
    g_string_free(m, TRUE);
  } else {
    reply_tool(id, o->str, FALSE);
  }
  g_string_free(o, TRUE);
  tasks_free(&t);
}

/* ---------------- 主循环 ---------------- */

static const char *instructions =
  "待办工具。会话开始时请先调用 todo_remind，并把过期/今天到期的条目告诉用户。";

void mcp_serve(void) {
  char *line = NULL;
  size_t cap = 0;
  while (getline(&line, &cap, stdin) > 0) {
    JP j = { line, line + strlen(line) };
    JP v;
    char *id_raw = NULL;      /* id 原样回显（数字或 null） */
    char *method = NULL;

    if (obj_find(&j, "id", &v)) {
      const char *s = v.p, *e = v.p;
      while (e < v.end && !strchr(",}] \t\r\n", *e)) e++;
      id_raw = g_strndup(s, (gsize)(e - s));
    }
    if (!obj_find(&j, "method", &v) || !parse_string(&v, &method)) {
      reply_error(id_raw, -32700, "无法解析 method");
      g_free(id_raw);
      continue;
    }

    if (strcmp(method, "initialize") == 0) {
      char *ver = NULL;
      JP iv;
      if (obj_find(&j, "params", &v)) {
        JP pv = v;
        if (obj_find(&pv, "protocolVersion", &iv)) {
          JP sv = iv;
          parse_string(&sv, &ver);
        }
      }
      GString *o = g_string_new("{\"protocolVersion\":\"");
      g_string_append(o, ver ? ver : "2025-06-18");
      g_string_append(o, "\",\"capabilities\":{\"tools\":{\"listChanged\":false}},");
      g_string_append(o, "\"serverInfo\":{\"name\":\"todo\",\"version\":\"0.1.0\"},\"instructions\":\"");
      jesc(o, instructions);
      g_string_append(o, "\"}");
      reply_ok(id_raw, o->str);
      g_string_free(o, TRUE);
      g_free(ver);
    } else if (strcmp(method, "tools/list") == 0) {
      reply_ok(id_raw, tools_json);
    } else if (strcmp(method, "tools/call") == 0) {
      char *name = NULL, *title = NULL, *due = NULL;
      gboolean include_done = FALSE;
      gint64 tid = -1;
      char *due_filter = NULL;

      JP params;
      if (obj_find(&j, "params", &params)) {
        JP pv = params, tmp, args;
        if (obj_find(&pv, "name", &tmp)) parse_string(&tmp, &name);
        pv = params;
        if (obj_find(&pv, "arguments", &args)) {
          JP av = args;
          if (obj_find(&av, "title", &tmp)) parse_string(&tmp, &title);
          av = args;
          if (obj_find(&av, "due", &tmp)) parse_string(&tmp, &due);
          av = args;
          if (obj_find(&av, "include_done", &tmp)) {
            const char *s = tmp.p;
            include_done = (strncmp(s, "true", 4) == 0);
          }
          av = args;
          if (obj_find(&av, "due", &tmp)) {
            /* due 也用于过滤参数：字符串里是 overdue/today/soon 时按过滤处理 */
          }
          av = args;
          if (obj_find(&av, "id", &tmp)) tid = g_ascii_strtoll(tmp.p, NULL, 10);
          av = args;
          if (obj_find(&av, "due", &tmp) && due) {
            if (!strcmp(due, "overdue") || !strcmp(due, "today") || !strcmp(due, "soon")) {
              due_filter = g_strdup(due);
            }
          }
        }
      }

      int filter = 0;
      if (due_filter && !strcmp(due_filter, "overdue")) filter = 1;
      else if (due_filter && !strcmp(due_filter, "today")) filter = 2;
      else if (due_filter && !strcmp(due_filter, "soon")) filter = 3;

      if (!name) reply_tool(id_raw, "缺少工具名", TRUE);
      else if (!strcmp(name, "todo_list")) tool_list(id_raw, include_done, filter);
      else if (!strcmp(name, "todo_add")) tool_add(id_raw, title, due);
      else if (!strcmp(name, "todo_complete")) tool_done_rm(id_raw, tid, FALSE);
      else if (!strcmp(name, "todo_remove")) tool_done_rm(id_raw, tid, TRUE);
      else if (!strcmp(name, "todo_remind")) tool_remind(id_raw);
      else reply_tool(id_raw, "未知工具", TRUE);

      g_free(name); g_free(title); g_free(due); g_free(due_filter);
    } else if (strcmp(method, "ping") == 0) {
      reply_ok(id_raw, "{}");
    } else if (strncmp(method, "notifications/", 14) == 0) {
      /* 通知：不应答 */
    } else {
      reply_error(id_raw, -32601, "method not found");
    }

    g_free(id_raw);
    g_free(method);
  }
  free(line);
}
