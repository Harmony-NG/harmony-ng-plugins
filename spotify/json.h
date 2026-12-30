/* Reads JSON in place: an object's own keys only, because the same names also occur deeper. Needs plugin.h
 * and hub_devices.h. */
#ifndef SPOTIFY_JSON_H
#define SPOTIFY_JSON_H

/* The end of the value at p */
static const char *skip(const char *p) {
    int depth = 0;
    for (; *p; p++) {
        if (*p == '"') {
            for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
            if (!*p) return p;
        } else if (*p == '{' || *p == '[') {
            depth++;
        } else if (*p == '}' || *p == ']') {
            if (depth == 0) return p;
            depth--;
        } else if (depth == 0 && *p == ',') {
            return p;
        } else {
            continue;
        }
        if (depth == 0) return p + 1;
    }
    return p;
}

static const char *space(const char *p) {
    while (*p == ' ' || *p == ',' || *p == ':' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    return p;
}

/* The value of key in the object at obj; NULL when missing or null */
static const char *val(const char *obj, const char *key) {
    if (!obj) return NULL;
    obj = space(obj);
    if (*obj != '{') return NULL;
    size_t kl = strlen(key);
    for (const char *p = space(obj + 1); *p == '"';) {
        const char *end = skip(p), *v = space(end);
        if ((size_t)(end - p) == kl + 2 && memcmp(p + 1, key, kl) == 0) return strncmp(v, "null", 4) == 0 ? NULL : v;
        p = space(skip(v));
    }
    return NULL;
}

/* A string or number as text; empty when missing, or something else, or longer than out */
static void str(const char *obj, const char *key, char *out, size_t sz) {
    char one[2048];
    const char *v = val(obj, key);
    out[0] = '\0';
    if (!v || *v == '{' || *v == '[') return;
    size_t n = (size_t)(skip(v) - v);
    if (n >= sizeof(one) - 5) return;
    snprintf(one, sizeof(one), "\"x\":%.*s", (int)n, v);
    plg_json_str(one, "x", out, sz);
    if (strlen(out) == sz - 1) out[0] = '\0'; /* a part of an id or address is none */
}

/* A name for a screen and for the Hub: cut where it is too long */
static void text_of(const char *obj, const char *key, char *out, size_t sz) {
    char raw[1024], one[2048];
    const char *v = val(obj, key);
    raw[0] = '\0';
    if (v && *v == '"') {
        size_t n = (size_t)(skip(v) - v);
        if (n > sizeof(one) - 5) n = sizeof(one) - 5;
        snprintf(one, sizeof(one), "\"x\":%.*s", (int)n, v);
        plg_json_str(one, "x", raw, sizeof(raw));
    }
    hub_media_text(raw, out, sz);
}

static long num(const char *obj, const char *key, long dflt) {
    const char *v = val(obj, key);
    if (!v || (*v != '-' && !isdigit((unsigned char)*v))) return dflt;
    double d = strtod(v, NULL);
    return d >= 2147483647.0 ? 2147483647L : d <= -2147483647.0 ? -2147483647L : (long)d;
}

static int yes(const char *obj, const char *key) {
    const char *v = val(obj, key);
    return v && strncmp(v, "true", 4) == 0;
}

/* The items of an array: first with NULL, then with the one before. NULL after the last. */
static const char *item(const char *arr, const char *prev) {
    if (!arr || *arr != '[') return NULL;
    const char *p = space(prev ? skip(prev) : arr + 1);
    return *p && *p != ']' && *p != '}' ? p : NULL; /* skip() does not get past a '}' */
}

/* An item that is a string */
static void item_str(const char *p, char *out, size_t sz) {
    char one[128];
    size_t n = (size_t)(skip(p) - p);
    out[0] = '\0';
    if (n >= sizeof(one) - 5) return;
    snprintf(one, sizeof(one), "\"x\":%.*s", (int)n, p);
    plg_json_str(one, "x", out, sz);
}
#endif
