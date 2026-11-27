/* The cJSON subset main/http_svc.c uses (manifest build + parse), for the
 * video harness only. Compiled per panel like stubs.c. Parses the JSON the
 * manifest uses - arrays, objects, strings (with \" \\ \/ \uXXXX ASCII
 * escapes), numbers, true/false/null - and refuses anything else. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

#define CAT_(a, b, c) a##b##_##c
#define CAT(a, b, c) CAT_(a, b, c)
#define F(name) CAT(u, UNIT, name)

static cJSON *mk(int t) { cJSON *c = calloc(1, sizeof(*c)); c->type = t; return c; }
static const char *ws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++; return p; }
static const char *pval(const char *p, cJSON **out);
static const char *pstr(const char *p, char **out)
{
    if (*p != '"') return NULL;
    p++;
    size_t cap = 64, n = 0;
    char *s = malloc(cap);
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            c = *p++;
            if (c == 'n') c = '\n'; else if (c == 't') c = '\t';
            else if (c == 'u') {
                unsigned v = 0;
                for (int i = 0; i < 4; i++) {
                    char h = *p++;
                    v = v * 16 + (unsigned)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                }
                c = (char)(v < 128 ? v : '?');
            } else if (c != '"' && c != '\\' && c != '/') { free(s); return NULL; }
        }
        if (n + 2 > cap) s = realloc(s, cap *= 2);
        s[n++] = c;
    }
    if (*p != '"') { free(s); return NULL; }
    s[n] = 0;
    *out = s;
    return p + 1;
}
static const char *pval(const char *p, cJSON **out)
{
    p = ws(p);
    if (*p == '[' || *p == '{') {
        int obj = *p == '{';
        cJSON *c = mk(obj ? cJSON_Object : cJSON_Array), *last = NULL;
        p = ws(p + 1);
        if (*p == (obj ? '}' : ']')) { *out = c; return p + 1; }
        for (;;) {
            char *key = NULL;
            if (obj) {
                p = pstr(ws(p), &key);
                if (!p) { F(cJSON_Delete)(c); return NULL; }
                p = ws(p);
                if (*p++ != ':') { free(key); F(cJSON_Delete)(c); return NULL; }
            }
            cJSON *it = NULL;
            p = pval(p, &it);
            if (!p) { free(key); F(cJSON_Delete)(c); return NULL; }
            it->string = key;
            if (last) { last->next = it; it->prev = last; } else c->child = it;
            last = it;
            p = ws(p);
            if (*p == ',') { p++; continue; }
            if (*p == (obj ? '}' : ']')) { *out = c; return p + 1; }
            F(cJSON_Delete)(c);
            return NULL;
        }
    }
    if (*p == '"') {
        cJSON *c = mk(cJSON_String);
        p = pstr(p, &c->valuestring);
        if (!p) { free(c); return NULL; }
        *out = c;
        return p;
    }
    if (!strncmp(p, "true", 4)) { *out = mk(cJSON_True); return p + 4; }
    if (!strncmp(p, "false", 5)) { *out = mk(cJSON_False); return p + 5; }
    if (!strncmp(p, "null", 4)) { *out = mk(cJSON_NULL); return p + 4; }
    char *e;
    double d = strtod(p, &e);
    if (e == p) return NULL;
    cJSON *c = mk(cJSON_Number);
    c->valuedouble = d;
    c->valueint = (int)d;
    *out = c;
    return e;
}
cJSON *F(cJSON_Parse)(const char *s)
{
    cJSON *c = NULL;
    const char *p = s ? pval(s, &c) : NULL;
    if (!p) return NULL;
    if (*ws(p)) { F(cJSON_Delete)(c); return NULL; }
    return c;
}
void F(cJSON_Delete)(cJSON *c)
{
    while (c) {
        cJSON *n = c->next;
        F(cJSON_Delete)(c->child);
        free(c->valuestring);
        free(c->string);
        free(c);
        c = n;
    }
}
int F(cJSON_IsArray)(const cJSON *c) { return c && c->type == cJSON_Array; }
int F(cJSON_IsNumber)(const cJSON *c) { return c && c->type == cJSON_Number; }
int F(cJSON_GetArraySize)(const cJSON *a)
{
    int n = 0;
    for (const cJSON *c = a ? a->child : NULL; c; c = c->next) n++;
    return n;
}
cJSON *F(cJSON_GetObjectItem)(const cJSON *o, const char *k)
{
    if (!o || o->type != cJSON_Object) return NULL;
    for (cJSON *c = o->child; c; c = c->next) if (c->string && !strcmp(c->string, k)) return c;
    return NULL;
}
char *F(cJSON_GetStringValue)(const cJSON *c) { return c && c->type == cJSON_String ? c->valuestring : NULL; }
cJSON *F(cJSON_CreateArray)(void) { return mk(cJSON_Array); }
cJSON *F(cJSON_CreateObject)(void) { return mk(cJSON_Object); }
static void add(cJSON *o, cJSON *it)
{
    cJSON **pp = &o->child, *prev = NULL;
    while (*pp) { prev = *pp; pp = &(*pp)->next; }
    *pp = it;
    it->prev = prev;
}
cJSON *F(cJSON_AddStringToObject)(cJSON *o, const char *k, const char *v)
{
    cJSON *c = mk(cJSON_String);
    c->string = strdup(k);
    c->valuestring = strdup(v);
    add(o, c);
    return c;
}
cJSON *F(cJSON_AddNumberToObject)(cJSON *o, const char *k, double v)
{
    cJSON *c = mk(cJSON_Number);
    c->string = strdup(k);
    c->valuedouble = v;
    add(o, c);
    return c;
}
int F(cJSON_AddItemToArray)(cJSON *a, cJSON *it) { add(a, it); return 1; }
static void pr(const cJSON *c, char **b, size_t *n, size_t *cap)
{
    char tmp[64];
    const char *s = tmp;
    if (*n + 600 > *cap) *b = realloc(*b, *cap = *cap * 2 + 600);
    switch (c->type) {
    case cJSON_Number: snprintf(tmp, sizeof(tmp), "%.17g", c->valuedouble); break;
    case cJSON_String: s = NULL; break;
    case cJSON_True: s = "true"; break;
    case cJSON_False: s = "false"; break;
    case cJSON_NULL: s = "null"; break;
    default: s = NULL;
    }
    if (c->type == cJSON_String) {
        (*b)[(*n)++] = '"';
        for (const char *p = c->valuestring; *p; p++) {
            if (*n + 8 > *cap) *b = realloc(*b, *cap *= 2);
            if (*p == '"' || *p == '\\') (*b)[(*n)++] = '\\';
            (*b)[(*n)++] = *p;
        }
        (*b)[(*n)++] = '"';
        return;
    }
    if (s) { size_t l = strlen(s); memcpy(*b + *n, s, l); *n += l; return; }
    int obj = c->type == cJSON_Object;
    (*b)[(*n)++] = obj ? '{' : '[';
    for (const cJSON *it = c->child; it; it = it->next) {
        if (it != c->child) (*b)[(*n)++] = ',';
        if (obj) {
            cJSON k = { 0 };
            k.type = cJSON_String;
            k.valuestring = it->string;
            pr(&k, b, n, cap);
            (*b)[(*n)++] = ':';
        }
        pr(it, b, n, cap);
        if (*n + 600 > *cap) *b = realloc(*b, *cap = *cap * 2 + 600);
    }
    (*b)[(*n)++] = obj ? '}' : ']';
}
char *F(cJSON_PrintUnformatted)(const cJSON *c)
{
    size_t n = 0, cap = 1024;
    char *b = malloc(cap);
    pr(c, &b, &n, &cap);
    b[n] = 0;
    return b;
}
