/* video harness: the cJSON subset main/http_svc.c uses, same struct shape
 * (cJSON_ArrayForEach walks child/next) - tools/video/stub_json.c */
#pragma once
#include <stddef.h>
typedef struct cJSON {
    struct cJSON *next, *prev, *child;
    int type;
    char *valuestring;
    int valueint;
    double valuedouble;
    char *string;
} cJSON;
#define cJSON_Invalid 0
#define cJSON_False 1
#define cJSON_True 2
#define cJSON_NULL 4
#define cJSON_Number 8
#define cJSON_String 16
#define cJSON_Array 32
#define cJSON_Object 64
#define cJSON_ArrayForEach(el, arr) \
    for (el = (arr != NULL) ? (arr)->child : NULL; el != NULL; el = el->next)
cJSON *cJSON_Parse(const char *s);
void cJSON_Delete(cJSON *c);
int cJSON_IsArray(const cJSON *c);
int cJSON_IsNumber(const cJSON *c);
int cJSON_GetArraySize(const cJSON *a);
cJSON *cJSON_GetObjectItem(const cJSON *o, const char *k);
char *cJSON_GetStringValue(const cJSON *c);
cJSON *cJSON_CreateArray(void);
cJSON *cJSON_CreateObject(void);
cJSON *cJSON_AddStringToObject(cJSON *o, const char *k, const char *v);
cJSON *cJSON_AddNumberToObject(cJSON *o, const char *k, double v);
int cJSON_AddItemToArray(cJSON *a, cJSON *it);
char *cJSON_PrintUnformatted(const cJSON *c);
