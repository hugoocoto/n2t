#define _GNU_SOURCE
#include "desktop.h"
#include "n2t_utf8.h"
#include <dirent.h>
#include <dlfcn.h>
#include "../tabs/launch_defaults.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* Load json-c only for catalog modes. The line picker and GUI have no JSON dependency. */
typedef struct json_object json;
static json *(*parse)(const char *);
static int (*get)(json *, const char *, json **);
static const char *(*string)(json *);
static int (*put)(json *);

int picker_load_json(void)
{
    if (parse) return 0;
#ifdef __APPLE__
    void *lib = dlopen("libjson-c.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("/opt/homebrew/lib/libjson-c.dylib", RTLD_NOW | RTLD_LOCAL);
#else
    void *lib = dlopen("libjson-c.so.5", RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libjson-c.so", RTLD_NOW | RTLD_LOCAL);
#endif
    if (!lib) return -ENOSYS;
    *(void **)(&get) = dlsym(lib, "json_pointer_get");
    *(void **)(&string) = dlsym(lib, "json_object_get_string");
    *(void **)(&put) = dlsym(lib, "json_object_put");
    if (get && string && put) *(void **)(&parse) = dlsym(lib, "json_tokener_parse");
    return parse ? 0 : -ENOSYS;
}

static const char *field(json *obj, const char *path)
{
    json *v = NULL;
    return !get(obj, path, &v) && v ? string(v) : "";
}

static bool enabled(json *obj, const char *path)
{
    return !strcmp(field(obj, path), "true");
}

/* The supervisor validates descriptors. Only selected apps become launch targets. */
int picker_application(picker_ui *p, n2t_catalog_item item)
{
    if (item.state != N2T_CATALOG_STATE_SELECTED || !item.descriptor.len) return 0;
    int rc = picker_load_json();
    if (rc) return rc;
    char *data = strndup(item.descriptor.data, item.descriptor.len);
    if (!data) return -ENOMEM;
    json *d = parse(data);
    free(data);
    if (!d) return -EPROTO;
    const char *id = field(d, "/id"), *name = field(d, "/name");
    if (strlen(id) != item.plugin_id.len || memcmp(id, item.plugin_id.data, item.plugin_id.len))
        rc = -EPROTO;
    if (rc || strcmp(field(d, "/roles/0"), "app") || (p->folders && strcmp(id, "term"))) goto out;
    char *key = NULL;
    if (asprintf(&key, "app:%s", id) < 0) {
        rc = -ENOMEM;
        goto out;
    }
    row *r = picker_append(p, (const char *[]){key, name, key, "Applications", id, "", ""});
    free(key);
    if (!r) {
        rc = -ENOMEM;
        goto out;
    }
    r->persistent = launch_persistent(id, enabled(d, "/default_persistent"));
    char *schema = NULL;
    size_t size = 0;
    FILE *f = open_memstream(&schema, &size);
    if (!f) {
        rc = -errno;
        goto out;
    }
    for (;;) {
        char path[64];
        snprintf(path, sizeof path, "/arguments/%zu", r->fields);
        json *a = NULL;
        if (get(d, path, &a)) break;
        const char *type = field(a, "/type"), *prompt = field(a, "/prompt"),
                   *arg = field(a, "/name");
        const char *def = field(a, "/default");
        bool required = enabled(a, "/required");
        if (!*type || !*arg || strpbrk(type, "\t\n") || strpbrk(prompt, "\t\n") ||
            strpbrk(arg, "\t\n") || strpbrk(def, "\t\n") || r->fields >= 256) {
            rc = -EPROTO;
            break;
        }
        char **options = realloc(r->options, (r->fields + 1) * sizeof *options);
        if (!options) {
            rc = -ENOMEM;
            break;
        }
        r->options = options;
        options[r->fields] = strdup(enabled(a, "/option") ? arg : "");
        if (!options[r->fields]) {
            rc = -ENOMEM;
            break;
        }
        fprintf(f, "%s%s%s\t%s%s%s", r->fields ? "\n" : "", required ? "!" : "", type,
                *prompt ? prompt : arg, required ? " *" : "",
                enabled(a, "/repeatable") ? " ..." : "");
        if (*def) fprintf(f, " (%s)", def);
        ++r->fields;
    }
    if (ferror(f)) rc = -EIO;
    if (fclose(f)) rc = -errno;
    free(r->value[PROMPT]);
    r->value[PROMPT] = schema;
out:
    put(d);
    return rc;
}

static int folder(picker_ui *p, const char *path)
{
    struct stat st;
    if (stat(path, &st) || !S_ISDIR(st.st_mode)) return 0;
    char *dir = realpath(path, NULL);
    if (!dir) return errno == ENOMEM ? -ENOMEM : 0;
    if (!n2t_utf8_valid(dir, strlen(dir)) || strpbrk(dir, "\t\n\r")) {
        free(dir);
        return 0;
    }
    for (size_t i = 0; i < p->count; i++)
        if (!strcmp(p->rows[i].value[KEY], dir)) {
            free(dir);
            return 0;
        }
    const char *home = getenv("HOME");
    size_t hlen = home && home[0] == '/' ? strlen(home) : 0;
    while (hlen > 1 && home[hlen - 1] == '/') hlen--;
    char *display = NULL;
    if (hlen && !strncmp(dir, home, hlen) && (!dir[hlen] || dir[hlen] == '/')) {
        if (asprintf(&display, "~%s", dir + hlen) < 0) {
            free(dir);
            return -ENOMEM;
        }
    }
    row *r = picker_append(
        p, (const char *[]){dir, display ? display : dir, dir, "Folders", "term", "", ""});
    if (r) r->persistent = launch_persistent("term", false);
    free(display);
    free(dir);
    return r ? 0 : -ENOMEM;
}

struct picker_root {
    char *path;
    DIR *stream;
    picker_root *next;
};

void picker_close_roots(picker_root *roots)
{
    while (roots) {
        picker_root *next = roots->next;
        if (roots->stream) closedir(roots->stream);
        free(roots->path);
        free(roots);
        roots = next;
    }
}

int picker_open_roots(picker_root **tail)
{
    const char *roots = getenv("N2T_FOLDER_ROOTS");
    if (!roots) roots = "~/Documents\n~/code\n~/.config\n~/Downloads\n~/uni\n~";
    while (*roots) {
        size_t len = strcspn(roots, "\n");
        char *root = NULL;
        if (*roots == '~' && (len == 1 || roots[1] == '/')) {
            const char *home = getenv("HOME");
            if (!home || home[0] != '/') return -EINVAL;
            if (asprintf(&root, "%s%.*s", home, (int)len - 1, roots + 1) < 0) return -ENOMEM;
        } else if (*roots == '/') {
            root = strndup(roots, len);
            if (!root) return -ENOMEM;
        } else return -EINVAL;
        roots += len + (roots[len] != 0);
        picker_root *entry = malloc(sizeof *entry);
        if (!entry) {
            free(root);
            return -ENOMEM;
        }
        *entry = (picker_root){root, opendir(root), NULL};
        *tail = entry;
        tail = &entry->next;
    }
    return 0;
}

static bool current_root(picker_root *root)
{
    struct stat opened, named;
    return root->stream && !fstat(dirfd(root->stream), &opened) && !stat(root->path, &named) &&
           opened.st_dev == named.st_dev && opened.st_ino == named.st_ino;
}

int picker_folders(picker_ui *p, picker_root *roots)
{
    const char *stale = "Folder root unavailable. Restart the picker to reload it.";
    for (; roots; roots = roots->next) {
        const char *root = roots->path;
        DIR *d = roots->stream;
        if (!current_root(roots)) {
            struct stat st;
            if (d || !stat(root, &st)) p->message = stale;
            continue;
        }
        size_t first = p->count;
        int rc = folder(p, root);
        rewinddir(d);
        while (!rc) {
            errno = 0;
            struct dirent *e = readdir(d);
            if (!e) {
                if (errno) rc = -errno;
                break;
            }
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char *path = NULL;
            if (asprintf(&path, "%s/%s", root, e->d_name) < 0) {
                rc = -ENOMEM;
                break;
            }
            rc = folder(p, path);
            free(path);
        }
        if (rc == -ENOMEM) return rc;
        if (rc || !current_root(roots)) {
            while (p->count > first) {
                row *r = &p->rows[--p->count];
                for (int j = 0; j < COLUMNS; ++j) free(r->value[j]);
            }
            p->message = stale;
        }
    }
    return 0;
}

static int token(n2t_bytes *args, const char *value)
{
    size_t len = strlen(value);
    if (len + 4 + args->len > N2T_MAX_PAYLOAD_LEN) return -E2BIG;
    uint8_t *buf = realloc((void *)args->data, args->len + 4 + len);
    if (!buf) return -ENOMEM;
    args->data = buf;
    int n = n2t_encode_text_item(buf + args->len, len + 4, &(n2t_text_item){{value, len}});
    if (n < 0) return n;
    args->len += n;
    return 0;
}

/* Split the additional arguments field without expansion or evaluation. */
static int extra_args(n2t_bytes *args, const char *s)
{
    while (*(s += strspn(s, " \t"))) {
        char word[4097], quote = 0;
        size_t n = 0;
        while (*s && (quote || (*s != ' ' && *s != '\t'))) {
            char c = *s++;
            if (c == quote)
                quote = 0;
            else if (!quote && (c == '\'' || c == '"'))
                quote = c;
            else if (c == '\\' && quote != '\'') {
                if (!*s) return -EINVAL;
                if (quote && *s != quote && *s != '\\') word[n++] = c;
                word[n++] = *s++;
            } else
                word[n++] = c;
        }
        if (quote) return -EINVAL;
        word[n] = 0;
        int rc = token(args, word);
        if (rc) return rc;
    }
    return 0;
}

int picker_arguments(picker_ui *p, n2t_bytes *args)
{
    if (p->folders) {
        /* An explicit directory distinguishes folder launches from new tabs. */
        int rc = token(args, "--cwd");
        return rc ? rc : token(args, p->current->value[KEY]);
    }
    row *r = p->form;
    if (!r) return 0;
    if ((size_t)(p->extra - PATH) != r->fields) return -EINVAL;
    bool gap = false, literal = false;
    /* Bridge commands consume every following token as a literal argument. */
    int extra_pass = !strcmp(r->value[PROGRAM], "wl") || !strcmp(r->value[PROGRAM], "x11");
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < r->fields; i++) {
            entry *e = &p->inputs[PATH + i];
            const char *opt = r->options[i];
            if (!!*opt != (pass == 0)) continue;
            if (!*e->text) {
                if (!*opt) gap = true;
                continue;
            }
            if (gap) return -EINVAL;
            char *arg = NULL;
            if (*opt) {
                bool flag = !strcmp(e->type, "boolean");
                if (asprintf(&arg, "--%s%s%s", opt, flag ? "" : "=", flag ? "" : e->text) < 0)
                    return -ENOMEM;
            } else if (e->text[0] == '-' && !literal) {
                int rc = token(args, "--");
                if (rc) return rc;
                literal = true;
            }
            int rc = token(args, arg ? arg : e->text);
            free(arg);
            if (rc) return rc;
        }
        if (pass == extra_pass) {
            int rc = extra_args(args, p->inputs[p->extra].text);
            if (rc) return rc;
        }
    }
    return 0;
}
