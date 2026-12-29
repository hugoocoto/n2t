#include "n2t_commands.h"
#include "n2t_keys.h"
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *const names[100] = {
    [40] = "Enter", "Esc", "Backspace", "Tab", "Space", "-", "=",
    [56] = "/",
    [58] = "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12",
    [73] = "Insert", "Home", "PageUp", "Delete", "End", "PageDown", "Right", "Left", "Down", "Up",
    [86] = "KPMinus", "KPPlus", "KPEnter",
    [98] = "KP0"
};
static const char letters[] = "abcdefghijklmnopqrstuvwxyz1234567890";
static const char *const modifiers[] = {"Ctrl+", "Alt+", "Shift+", "Super+"};

bool n2t_chord_parse(const char *s, n2t_chord *out)
{
    if (!s || !out) return false;
    unsigned mods = 0, key = 0;
    if (!strncasecmp(s, "Leader+", 7)) {
        mods = N2T_CHORD_LEADER;
        s += 7;
    }
    for (;;) {
        unsigned bit = 0;
        if (!strncasecmp(s, "C-", 2)) {
            bit = 1;
            s += 2;
        } else if (!strncasecmp(s, "M-", 2)) {
            bit = 2;
            s += 2;
        } else {
            for (unsigned i = 0; i < 4; i++) {
                size_t n = strlen(modifiers[i]);
                if (!strncasecmp(s, modifiers[i], n)) {
                    bit = 1u << i;
                    s += n;
                    break;
                }
            }
        }
        if (!bit) break;
        if (mods & bit) return false;
        mods |= bit;
    }
    if (!*s) return false;
    if (!s[1]) {
        if (*s >= 'A' && *s <= 'Z') {
            key = 4 + *s - 'A';
            mods |= N2T_CHORD_SHIFT;
        } else if (*s == '?') {
            key = 56;
            mods |= N2T_CHORD_SHIFT;
        } else {
            const char *p = strchr(letters, *s);
            if (p) key = 4 + (unsigned)(p - letters);
        }
    }
    for (unsigned i = 40; !key && i < 100; i++)
        if (names[i] && !strcasecmp(names[i], s)) key = i;
    if (!key) return false;
    *out = (n2t_chord){key, mods};
    return true;
}

bool n2t_chord_format(n2t_chord c, char out[N2T_CHORD_SIZE])
{
    if (c.key >= 100 || !out || (c.mods & ~31u)) return false;
    const char *name = names[c.key];
    char ch[2] = {0};
    if (c.key >= 4 && c.key < 40) {
        ch[0] = letters[c.key - 4];
        name = ch;
    }
    if (!name) return false;
    if (c.key == 56 && (c.mods & N2T_CHORD_SHIFT)) {
        name = "?";
        c.mods &= ~N2T_CHORD_SHIFT;
    }
    strcpy(out, c.mods & N2T_CHORD_LEADER ? "Leader+" : "");
    for (unsigned i = 0; i < 4; i++)
        if (c.mods & (1u << i)) strcat(out, modifiers[i]);
    strcat(out, name);
    return true;
}

enum { MAX_COMMANDS = 256, ID_SIZE = 128 };
typedef struct {
    char id[ID_SIZE];
    unsigned count;
    n2t_chord keys[N2T_COMMAND_KEYS];
} mapping;
typedef struct {
    mapping defaults;
    char description[256], context[68];
    bool available, read_only_allowed, requires_app, physical, repeatable;
} command;
typedef struct {
    n2t_chord prefix;
    unsigned count;
    mapping overrides[MAX_COMMANDS];
} config;
typedef struct {
    const command *cmd;
    n2t_chord chord;
    unsigned usage, position;
    bool suffix, denied, conflict;
} binding;
typedef struct {
    uint64_t serial;
    const command *repeat;
    bool pass, release_only;
} press;
struct n2t_commands {
    char *host;
    FILE *log;
    config cfg;
    command commands[MAX_COMMANDS];
    unsigned count, length;
    binding bindings[MAX_COMMANDS * N2T_COMMAND_KEYS];
    n2t_command_focus focus;
    bool ready, editing, picker, spectator, private_editor, modal, armed, presented;
    uint64_t started;
    const command *stop;
    n2t_stop_choice choice, pressed;
    press held[256];
    uint64_t released[256];
    unsigned next_release;
};

static bool same(n2t_chord a, n2t_chord b) { return a.key == b.key && a.mods == b.mods; }

static bool segment(const char *s, size_t n)
{
    return n && n <= 63 && *s >= 'a' && *s <= 'z' && strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789_-") == n;
}

static bool valid_id(const char *s)
{
    if (!s || strlen(s) >= ID_SIZE || !strchr(s, '.')) return false;
    for (const char *p = s;;) {
        size_t n = strcspn(p, ".");
        if (!segment(p, n) && !(p != s && n == 1 && *p >= '0' && *p <= '9')) return false;
        if (!p[n]) return true;
        p += n + 1;
    }
}

static bool label(const char *s)
{
    if (!s || !*s || strlen(s) >= 256) return false;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        unsigned c = *p++;
        if (c < 32 || c == 127) return false;
        if (c < 128) continue;
        if (c < 194 || c > 244) return false;
        unsigned n = c < 224 ? 1 : c < 240 ? 2 : 3;
        c &= 63u >> n;
        for (unsigned i = 0; i < n; i++) {
            if ((*p & 192) != 128) return false;
            c = c * 64 + (*p++ & 63);
        }
        if (c < 160 || (n == 2 && c < 2048) || (n == 3 && c < 65536) || (c >= 0xd800 && c <= 0xdfff) ||
            c > 0x10ffff || c == 0x2028 || c == 0x2029)
            return false;
    }
    return true;
}

static command *find(n2t_commands *r, const char *id)
{
    for (unsigned i = 0; i < r->count; i++)
        if (!strcmp(r->commands[i].defaults.id, id)) return &r->commands[i];
    return NULL;
}

static bool append(mapping *m, const char *key)
{
    n2t_chord c;
    if (m->count == N2T_COMMAND_KEYS || !n2t_chord_parse(key, &c) || (c.mods & N2T_CHORD_LEADER))
        return false;
    for (unsigned i = 0; i < m->count; i++)
        if (same(m->keys[i], c)) return false;
    m->keys[m->count++] = c;
    return true;
}

bool n2t_commands_register(n2t_commands *r, const n2t_command_spec *s)
{
    if (!s || !valid_id(s->id) || !label(s->description) || !s->context || r->count == MAX_COMMANDS ||
        find(r, s->id))
        return false;
    const char *ctx = s->context;
    if (!strncmp(ctx, "app:", 4)) {
        size_t n = strlen(ctx + 4);
        if (!segment(ctx + 4, n) || strncmp(s->id, ctx + 4, n) || s->id[n] != '.') return false;
    } else if (strcmp(ctx, "global") && strcmp(ctx, "leader") && strcmp(ctx, "overview") &&
               strcmp(ctx, "picker") && strcmp(ctx, "search") && strcmp(ctx, "modal"))
        return false;
    command c = {.available = s->available,
                 .read_only_allowed = s->read_only_allowed,
                 .requires_app = s->requires_app};
    strcpy(c.defaults.id, s->id);
    strcpy(c.description, s->description);
    strcpy(c.context, ctx);
    for (unsigned i = 0; i < N2T_COMMAND_KEYS; i++)
        if (s->shortcuts[i] && (i != c.defaults.count || !append(&c.defaults, s->shortcuts[i]))) return false;
    r->commands[r->count++] = c;
    r->ready = false;
    return true;
}

bool n2t_commands_available(n2t_commands *r, const char *id, bool available)
{
    command *c = find(r, id);
    if (!c) return false;
    c->available = available;
    r->ready = false;
    return true;
}

typedef struct {
    const char *id, *description;
    bool ro, repeat;
    const char *keys[4];
} entry;

static const entry widgets[] = {
    {"picker.accept", "Open selection", 0, 0, {"Enter", "KPEnter"}},
    {"picker.cancel", "Clear search or go back", 1, 0, {"Esc"}},
    {"picker.search", "Search", 1, 0, {"Ctrl+f"}},
    {"picker.up", "Previous item", 1, 1, {"Up", "Ctrl+k", "Ctrl+p"}},
    {"picker.down", "Next item", 1, 1, {"Down", "Ctrl+j", "Ctrl+n"}},
    {"picker.page_up", "Previous page or group", 1, 1, {"PageUp"}},
    {"picker.page_down", "Next page or group", 1, 1, {"PageDown"}},
    {"picker.refresh", "Refresh sessions", 1, 0, {"F5"}},
    {"picker.persist", "Toggle persistence", 0, 0, {"Ctrl+Shift+p"}},
    {"picker.stop", "Confirm stop for all viewers", 0, 0, {"Ctrl+Delete"}},
    {"picker.configure", "Configure app", 0, 0, {"Backspace"}},
    {"picker.next_field", "Next field", 1, 1, {"Tab", "Down", "Ctrl+j", "Ctrl+n"}},
    {"picker.prev_field", "Previous field", 1, 1, {"Shift+Tab", "Up", "Ctrl+k", "Ctrl+p"}},
    {"search.left", "Move caret left", 1, 1, {"Left"}},
    {"search.right", "Move caret right", 1, 1, {"Right"}},
    {"search.backspace", "Delete previous character", 1, 1, {"Backspace"}},
    {"search.delete", "Delete next character", 1, 1, {"Delete"}},
    {"search.clear", "Clear field", 1, 0, {"Ctrl+u"}},
    {"search.delete_word", "Delete previous word", 1, 1, {"Ctrl+w"}},
    {"search.home", "Start of field", 1, 0, {"Home", "Ctrl+a"}},
    {"search.end", "End of field", 1, 0, {"End", "Ctrl+e"}},
    {"search.paste", "Paste into field", 0, 0, {"Ctrl+v"}},
    {"search.submit", "Submit field", 0, 0, {"Enter", "KPEnter"}},
    {"search.cancel", "Cancel editing", 1, 0, {"Esc"}},
    {0}};
static const entry navigation[] = {{"search", "Search", 0, 0, {"/"}},
                                   {"down", "Next item", 0, 1, {"j", "Down", "Ctrl+n"}},
                                   {"up", "Previous item", 0, 1, {"k", "Up", "Ctrl+p"}},
                                   {"open", "Open selection", 0, 0, {"Enter", "Ctrl+o"}},
                                   {"cancel", "Leave search or quit", 0, 0, {"Esc", "Ctrl+c"}},
                                   {"page_up", "Previous page", 0, 1, {"PageUp"}},
                                   {"page_down", "Next page", 0, 1, {"PageDown"}},
                                   {"clear", "Clear search", 0, 0, {"Ctrl+u"}},
                                   {"delete_word", "Delete word", 0, 1, {"Ctrl+w"}},
                                   {0}};
static const entry prompt[] = {{"prompt.submit", "Submit initial prompt", 0, 0, {"Enter"}},
                               {"prompt.cancel", "Cancel initial prompt", 0, 0, {"Esc"}},
                               {"prompt.clear", "Clear prompt", 0, 0, {"Ctrl+u"}},
                               {0}};

static bool entries(n2t_commands *r, const char *app, const entry *e)
{
    char id[ID_SIZE], context[68];
    for (; e->id; e++) {
        snprintf(id, sizeof id, "%s%s%s", app ? app : "", app ? "." : "", e->id);
        if (app)
            snprintf(context, sizeof context, "app:%s", app);
        else
            snprintf(context, sizeof context, "%.*s", (int)strcspn(id, "."), id);
        n2t_command_spec s = {.id = id,
                              .description = e->description,
                              .context = context,
                              .available = true,
                              .read_only_allowed = e->ro};
        memcpy(s.shortcuts, e->keys, sizeof e->keys);
        if (!n2t_commands_register(r, &s)) return false;
        r->commands[r->count - 1].repeatable = e->repeat;
    }
    return true;
}

static bool defaults(n2t_commands *r, const char *owner, const n2t_mapping *map)
{
    static const char *const local[] = {
        [CMD_HELP] = "help", [CMD_ALL] = "all", [CMD_RUNNING] = "running",
        [CMD_FOLDERS] = "folders", [CMD_TREE] = "tree", [CMD_OVERVIEW] = "overview",
        [CMD_TERM] = "tab.new", [CMD_POPOUT] = "tab.popout", [CMD_ATTENTION] = "attention",
        [CMD_WINDOW] = "window.new", [CMD_NEXT] = "tab.next", [CMD_PREV] = "tab.prev",
        [CMD_PIN] = "persist", [CMD_STOP] = "stop", [CMD_DETACH] = "detach",
        [CMD_DETACH_TAB] = "detach", [CMD_SEARCH] = "search", [CMD_LEFT] = "left",
        [CMD_DOWN] = "down", [CMD_UP] = "up", [CMD_RIGHT] = "right",
        [CMD_FIRST] = "first", [CMD_LAST] = "last", [CMD_MOVE_LEFT] = "move_left",
        [CMD_MOVE_RIGHT] = "move_right", [CMD_MOVE_DOWN] = "move_down", [CMD_MOVE_UP] = "move_up",
        [CMD_RENAME] = "rename", [CMD_QUIT] = "quit", [CMD_FIT] = "fit",
        [CMD_RESET] = "reset", [CMD_IN] = "zoom_in", [CMD_OUT] = "zoom_out",
        [CMD_PAGE_UP] = "page_up", [CMD_PAGE_DOWN] = "page_down", [CMD_CLEAR] = "clear",
        [CMD_RELOAD] = "reload", [CMD_PARENT] = "parent", [CMD_PASTE] = "paste",
    };
    bool leader = map == leader_keys, overview = map == overview_keys;
    char ctx[68];
    snprintf(ctx, sizeof ctx, "%s%s", leader || overview ? "" : "app:", leader ? "leader" : owner);
    for (const n2t_mapping *m = map; m->keys; m++) {
        bool numbered = m->action == CMD_NUMBER;
        for (unsigned i = 0; i < (numbered ? 9u : 1u); i++) {
            char id[ID_SIZE], key[N2T_CHORD_SIZE], alt[N2T_CHORD_SIZE];
            if (numbered)
                snprintf(id, sizeof id, "%s.tab.%u", owner, i + 1);
            else
                snprintf(id, sizeof id, "%s.%s", owner,
                         leader && m->action == CMD_DETACH_TAB ? "tab.detach" : local[m->action]);
            bool text = m->flags & MAP_TEXT;
            n2t_command_spec s = {.id = id,
                                  .context = ctx,
                                  .description = m->description,
                                  .available = true,
                                  .requires_app = (m->flags & MAP_APP) != 0,
                                  .read_only_allowed =
                                      (leader || overview) && !(m->flags & (MAP_WRITE | MAP_APP))};
            if (!m->key)
                s.shortcuts[0] = m->keys;
            else if (text) {
                snprintf(key, sizeof key, "%c", (int)(m->key + i));
                s.shortcuts[0] = m->key == ' ' ? "Space" : key;
            } else {
                if (!n2t_chord_format((n2t_chord){m->key + i, 0}, key)) return false;
                s.shortcuts[0] = key;
            }
            if (m->alt && !text) {
                if (!n2t_chord_format((n2t_chord){m->alt, 0}, alt)) return false;
                s.shortcuts[1] = alt;
            }
            if (overview && m->action == CMD_SEARCH) s.shortcuts[1] = "Ctrl+f";
            if (text && m->action == CMD_LEFT) s.shortcuts[1] = "Left";
            if (text && m->action == CMD_RIGHT) s.shortcuts[1] = "Right";
            if (overview && (m->action == CMD_DOWN || m->action == CMD_UP)) {
                bool down = m->action == CMD_DOWN;
                s.shortcuts[1] = down ? "Down" : "Up";
                s.shortcuts[2] = down ? "Ctrl+j" : "Ctrl+k";
                s.shortcuts[3] = down ? "Ctrl+n" : "Ctrl+p";
            }
            if (m->action == CMD_PARENT) s.shortcuts[1] = "Alt+Up";
            if (m->action == CMD_RELOAD) s.shortcuts[0] = "Ctrl+r";
            if (m->action == CMD_PASTE) s.shortcuts[0] = "Ctrl+Shift+v";
            if (!n2t_commands_register(r, &s)) return false;
            command *c = &r->commands[r->count - 1];
            c->physical = m->key && !text;
            c->repeatable = (m->action >= CMD_LEFT && m->action <= CMD_RIGHT) || m->action == CMD_PAGE_UP ||
                            m->action == CMD_PAGE_DOWN;
        }
    }
    return true;
}

n2t_commands *n2t_commands_new(const char *host, FILE *diagnostics)
{
    n2t_commands *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->host = strdup(host ? host : "local");
    r->log = diagnostics;
    r->cfg.prefix = (n2t_chord){44, N2T_CHORD_CTRL};
    n2t_command_spec trigger = {.id = "desktop.leader",
                                .context = "global",
                                .description = "Start command sequence",
                                .available = true,
                                .read_only_allowed = true};
    if (r->host && n2t_commands_register(r, &trigger) && defaults(r, "desktop", leader_keys) &&
        defaults(r, "overview", overview_keys) && entries(r, NULL, widgets) &&
        entries(r, "files", navigation) && entries(r, "pdf", prompt) &&
        entries(r, "image", prompt) && entries(r, "layout", prompt) && entries(r, "web", prompt) &&
        defaults(r, "image", viewer_keys) && defaults(r, "pdf", viewer_keys) &&
        defaults(r, "pdf", pdf_keys) && defaults(r, "board", board_keys) && defaults(r, "demo", demo_keys) &&
        defaults(r, "layout", layout_keys) && defaults(r, "files", files_keys) &&
        defaults(r, "term", term_keys))
        return r;
    n2t_commands_free(r);
    return NULL;
}

void n2t_commands_free(n2t_commands *r)
{
    if (r) free(r->host);
    free(r);
}

static const char *string_at(lua_State *L, int index)
{
    if (lua_type(L, index) != LUA_TSTRING) return NULL;
    size_t n;
    const char *s = lua_tolstring(L, index, &n);
    return strlen(s) == n ? s : NULL;
}

static const char *value(lua_State *L)
{
    if (lua_isboolean(L, -1) && !lua_toboolean(L, -1)) return "";
    return string_at(L, -1);
}

static bool prefix(const char *s, n2t_chord *out)
{
    *out = (n2t_chord){0};
    return s && (!*s || (n2t_chord_parse(s, out) && !(out->mods & N2T_CHORD_LEADER)));
}

static bool read_config(lua_State *L, n2t_commands *r, config *cfg, const char *cli, const char *saved)
{
    const char *setting = "Config";
    unsigned index = 0;
    if (!lua_istable(L, 1)) goto invalid;
    const char *fields[] = {"prefix", "leader"};
    const char *chosen = saved ? saved : "C-Space";
    for (unsigned i = 0; i < 2; i++) {
        setting = fields[i];
        lua_pushstring(L, setting);
        lua_rawget(L, 1);
        if (!lua_isnil(L, -1)) {
            chosen = value(L);
            if (!prefix(chosen, &cfg->prefix)) goto invalid;
        }
        lua_pop(L, 1);
    }
    setting = cli ? "--prefix" : "prefix";
    if (!prefix(cli ? cli : chosen, &cfg->prefix)) goto invalid;
    setting = "mappings";
    lua_pushliteral(L, "mappings");
    lua_rawget(L, 1);
    if (lua_isnil(L, 2)) return true;
    if (!lua_istable(L, 2)) goto invalid;
    lua_pushnil(L);
    while (lua_next(L, 2)) {
        const char *id = string_at(L, 3);
        setting = "mappings";
        index = 0;
        if (!valid_id(id) || cfg->count == MAX_COMMANDS) goto invalid;
        setting = id;
        if (!strcmp(id, "desktop.leader")) goto invalid;
        mapping *m = &cfg->overrides[cfg->count++];
        strcpy(m->id, id);
        if (lua_istable(L, 4)) {
            unsigned count = 0;
            lua_pushnil(L);
            while (lua_next(L, 4)) {
                if (++count > N2T_COMMAND_KEYS) goto invalid;
                lua_pop(L, 1);
            }
            if (!count) goto invalid;
            for (index = 1; index <= count; index++) {
                lua_rawgeti(L, 4, index);
                if (!append(m, string_at(L, 5))) goto invalid;
                lua_pop(L, 1);
            }
        } else {
            const char *s = value(L);
            if (!s || (*s && !append(m, s))) goto invalid;
        }
        lua_pop(L, 1);
    }
    return true;
invalid:
    if (r->log) fprintf(r->log, "%s invalid Config.%s[%u]\n", r->host, setting, index);
    return false;
}

bool n2t_commands_load(n2t_commands *r, const char *source, const char *cli, const char *saved)
{
    lua_State *L = luaL_newstate();
    if (!L) return false;
    luaL_openlibs(L);
    config *cfg = calloc(1, sizeof *cfg);
    bool ok = false;
    if (luaL_loadstring(L, source ? source : "return {}") || lua_pcall(L, 0, 1, 0)) {
        const char *error = lua_tostring(L, -1);
        if (r->log) fprintf(r->log, "%s Config: %s\n", r->host, error ? error : "Lua error");
    } else if (cfg && read_config(L, r, cfg, cli, saved)) {
        for (unsigned i = 0; i < cfg->count; i++) {
            const char *id = cfg->overrides[i].id;
            if (r->log && !find(r, id)) fprintf(r->log, "%s unresolved %s\n", r->host, id);
        }
        r->cfg = *cfg;
        r->ready = r->armed = false;
        ok = true;
    }
    free(cfg);
    lua_close(L);
    return ok;
}

static bool printable(n2t_chord c)
{
    return !(c.mods & ~N2T_CHORD_SHIFT) &&
           ((c.key >= 4 && c.key <= 39) || (c.key >= 44 && c.key <= 56) ||
            (c.key >= 84 && c.key <= 99 && c.key != 88));
}

static bool is_stop(const char *id)
{
    return !strcmp(id, "desktop.stop") || !strcmp(id, "overview.stop") || !strcmp(id, "picker.stop");
}

static bool active(const n2t_commands *r, const command *c, const char *component)
{
    const n2t_command_focus *f = &r->focus;
    const char *id = c->defaults.id, *ctx = c->context;
    if (!strcmp(component, "modal")) return !strcmp(ctx, "modal");
    if (!strcmp(ctx, "global") || !strcmp(ctx, "leader")) return true;
    bool navigation_app = f->app && !strcmp(f->app, "files");
    if (!strncmp(ctx, "app:", 4)) {
        if (!f->app || strcmp(f->app, ctx + 4)) return false;
        if (f->prompt != (strstr(id, ".prompt.") != NULL)) return false;
        if (r->editing && navigation_app) {
            const char *action = strchr(id, '.');
            return !strcmp(action, ".open") || !strcmp(action, ".cancel") || !strcmp(action, ".clear") ||
                   !strcmp(action, ".delete_word");
        }
        return true;
    }
    if (!strcmp(ctx, "search")) {
        if (!r->editing) return false;
        if (!strcmp(id, "search.backspace") && f->configurable && !strcmp(component, "picker")) return false;
        if (!strcmp(id, "search.submit") || !strcmp(id, "search.cancel"))
            return !r->picker && !f->prompt && !navigation_app;
        if (!strcmp(id, "search.clear")) return !f->prompt && !navigation_app;
        if (!strcmp(id, "search.delete_word")) return !navigation_app;
        return true;
    }
    bool overview = !strcmp(component, "overview");
    if (!strcmp(ctx, "overview"))
        return overview && (!r->editing || (strcmp(id, "overview.left") && strcmp(id, "overview.right")));
    if (strcmp(ctx, "picker") || !r->picker) return false;
    if (!strcmp(id, "picker.search")) return !overview;
    if (!strcmp(id, "picker.up") || !strcmp(id, "picker.down")) return !overview && !f->form;
    if (!strcmp(id, "picker.prev_field") || !strcmp(id, "picker.next_field")) return f->form;
    if (!strcmp(id, "picker.configure")) return f->configurable && !overview;
    if (!strcmp(id, "picker.persist") || !strcmp(id, "picker.stop") || !strcmp(id, "picker.refresh"))
        return f->session_list || overview;
    return true;
}

static bool allowed(const n2t_commands *r, const command *c)
{
    const n2t_command_focus *f = &r->focus;
    const char *id = c->defaults.id;
    if (!c->available) return false;
    if (c->requires_app && (!f->app || r->picker)) {
        if (!f->component || strcmp(f->component, "overview")) return false;
        if (strcmp(id, "desktop.tab.new") && strcmp(id, "desktop.folders") && strcmp(id, "desktop.all"))
            return false;
    }
    if (r->spectator && (!f->private_ui || !c->read_only_allowed || !strncmp(c->context, "app:", 4) ||
                         (!strcmp(c->context, "search") && !r->private_editor)))
        return false;
    if (!strcmp(id, "picker.accept")) return f->accept_allowed;
    if ((!strcmp(id, "picker.persist") || !strcmp(id, "picker.stop") ||
         (!strcmp(c->context, "overview") && !c->read_only_allowed)) &&
        !f->manageable)
        return false;
    if (is_stop(id) && (!f->session_id || !f->launch_id)) return false;
    return true;
}

static int group(const command *c)
{
    if (!strcmp(c->context, "global") || !strcmp(c->context, "leader")) return 0;
    return !strncmp(c->context, "app:", 4) ? 2 : 1;
}

static int order(const void *pa, const void *pb)
{
    const binding *a = pa, *b = pb;
    int diff = group(a->cmd) - group(b->cmd);
    if (!diff) diff = strcmp(a->cmd->defaults.id, b->cmd->defaults.id);
    return diff ? diff : (int)a->position - (int)b->position;
}

static unsigned optional_mods(const n2t_commands *r, bool suffix)
{
    return suffix ? r->cfg.prefix.mods & ~N2T_CHORD_SHIFT : 0;
}

static bool matches(const binding *b, n2t_chord event, unsigned prefix_mods)
{
    return event.key == b->chord.key && (event.mods & b->chord.mods) == b->chord.mods &&
           !(event.mods & ~(b->chord.mods | prefix_mods));
}

static int string_order(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

typedef struct {
    const char *context;
    n2t_chord event;
    bool suffix;
} collision;

static int collision_order(const void *pa, const void *pb)
{
    const collision *a = pa, *b = pb;
    int diff = strcmp(a->context, b->context);
    if (diff) return diff;
    char x[N2T_CHORD_SIZE], y[N2T_CHORD_SIZE];
    n2t_chord_format(a->event, x);
    n2t_chord_format(b->event, y);
    return strcmp(x, y);
}

static size_t conflicts(n2t_commands *r, bool suffix, const char *context, collision *out)
{
    bool seen[100][16] = {{false}};
    size_t count = 0;
    unsigned mods = optional_mods(r, suffix);
    for (unsigned i = 0; i < r->length; i++) {
        binding *a = &r->bindings[i];
        if (a->denied || a->suffix != suffix) continue;
        for (unsigned j = 0; j < i; j++) {
            binding *b = &r->bindings[j];
            if (b->denied || b->suffix != suffix || b->cmd == a->cmd || a->chord.key != b->chord.key ||
                ((a->chord.mods ^ b->chord.mods) & ~mods))
                continue;
            /* An overlap at a binding's required mask covers all its optional modifiers. */
            unsigned required = a->chord.mods | b->chord.mods;
            if (required == a->chord.mods) a->conflict = true;
            if (required == b->chord.mods) b->conflict = true;
            for (unsigned mask = required; mask <= (required | mods); mask++) {
                n2t_chord event = {a->chord.key, mask};
                if (seen[event.key][mask] || !matches(a, event, mods) || !matches(b, event, mods))
                    continue;
                seen[event.key][mask] = true;
                out[count++] = (collision){context, event, suffix};
            }
        }
    }
    return count;
}

static void report(const n2t_commands *r, collision *list, size_t count)
{
    qsort(list, count, sizeof *list, collision_order);
    for (size_t i = 0; i < count; i++) {
        bool suffix = list[i].suffix;
        unsigned mods = optional_mods(r, suffix);
        n2t_chord event = list[i].event;
        char key[N2T_CHORD_SIZE];
        n2t_chord_format(event, key);
        const char *ids[MAX_COMMANDS];
        size_t n = 0;
        for (unsigned j = 0; j < r->length; j++) {
            const binding *b = &r->bindings[j];
            const char *id = b->cmd->defaults.id;
            if (b->suffix == suffix && !b->denied && matches(b, event, mods) && (!n || ids[n - 1] != id))
                ids[n++] = id;
        }
        qsort(ids, n, sizeof *ids, string_order);
        fprintf(r->log, "%s %s %s", r->host, list[i].context, key);
        for (size_t j = 0; j < n; j++) fprintf(r->log, " %s", ids[j]);
        fputc('\n', r->log);
    }
}

static void reset_prompt(n2t_commands *r)
{
    r->presented = false;
    r->choice = N2T_STOP_CANCEL;
    r->pressed = N2T_STOP_NONE;
}

n2t_stop_choice n2t_commands_stop_choice(const n2t_commands *r)
{
    return r->stop ? r->choice : N2T_STOP_NONE;
}

static void blur(n2t_commands *r)
{
    r->armed = false;
    reset_prompt(r);
    memset(r->held, 0, sizeof r->held);
    memset(r->released, 0, sizeof r->released);
}

static void cancel(n2t_commands *r)
{
    blur(r);
    r->stop = NULL;
}

size_t n2t_commands_resolve(n2t_commands *r, const n2t_command_focus *f)
{
    const char *component = f->component ? f->component : "";
    bool spectator = f->read_only || f->target_read_only;
    bool modal = !strcmp(component, "modal");
    bool editing = !modal && (f->editing || f->form || f->prompt || !strcmp(component, "search"));
    bool private_editor =
        editing && f->private_ui && !f->prompt &&
        (!strcmp(component, "picker") || !strcmp(component, "search") || !strcmp(component, "overview"));
    if (r->focus.epoch != f->epoch || r->focus.session_id != f->session_id ||
        r->focus.launch_id != f->launch_id || r->spectator != spectator ||
        r->focus.private_ui != f->private_ui || r->modal != modal || r->editing != editing ||
        r->private_editor != private_editor)
        cancel(r);
    r->modal = modal;
    r->private_editor = private_editor;
    r->focus = *f;
    r->spectator = spectator;
    r->picker = !strcmp(component, "overview") || !strcmp(component, "picker");
    r->editing = editing;
    r->length = 0;
    r->ready = true;
    bool stop_live = false;
    for (unsigned i = 0; i < r->count; i++) {
        const command *c = &r->commands[i];
        if (!active(r, c, component)) continue;
        bool denied = !allowed(r, c);
        if (c == r->stop && !denied) stop_live = true;
        const mapping *m = &c->defaults;
        for (unsigned j = 0; j < r->cfg.count; j++)
            if (!strcmp(m->id, r->cfg.overrides[j].id)) {
                m = &r->cfg.overrides[j];
                break;
            }
        bool suffix = !strcmp(c->context, "leader");
        unsigned count = i == 0 ? (r->cfg.prefix.key != 0) : m->count;
        for (unsigned j = 0; j < count; j++) {
            n2t_chord key = i == 0 ? r->cfg.prefix : m->keys[j];
            unsigned usage = c->physical && m == &c->defaults ? key.key : 0;
            if (usage && f->layout && f->layout[usage].key) {
                n2t_chord translated = f->layout[usage];
                char buf[N2T_CHORD_SIZE];
                if ((translated.mods & ~15u) || !n2t_chord_format(translated, buf)) continue;
                key.key = translated.key;
                key.mods |= translated.mods;
            }
            if (r->editing && printable(key) && !suffix) continue;
            r->bindings[r->length++] = (binding){c, key, usage, j, suffix, denied, false};
        }
    }
    if (!stop_live) r->stop = NULL;
    qsort(r->bindings, r->length, sizeof(binding), order);
    char context[68];
    if (*component)
        snprintf(context, sizeof context, "%s", component);
    else if (f->app)
        snprintf(context, sizeof context, "app:%s", f->app);
    else
        strcpy(context, "global");
    collision list[2 * 100 * 16];
    size_t n = conflicts(r, false, context, list);
    bool trigger = false;
    for (unsigned i = 0; i < r->length; i++) {
        binding *b = &r->bindings[i];
        if (b->cmd == r->commands && !b->denied && !b->conflict) trigger = true;
    }
    if (trigger)
        n += conflicts(r, true, "leader", list + n);
    else {
        r->armed = false;
        for (unsigned i = 0; i < r->length; i++)
            if (r->bindings[i].suffix) r->bindings[i].denied = true;
    }
    if (n && r->log) report(r, list, n);
    return n;
}

size_t n2t_commands_help(const n2t_commands *r, n2t_command_help *rows, size_t capacity)
{
    if (!r->ready || r->stop) return 0;
    size_t count = 0;
    const command *last = NULL;
    char prefix_name[N2T_CHORD_SIZE] = "";
    n2t_chord_format(r->cfg.prefix, prefix_name);
    for (unsigned i = 0; i < r->length; i++) {
        const binding *b = &r->bindings[i];
        const command *c = b->cmd;
        if (b->denied || b->conflict) continue;
        if (last != c) {
            if (count < capacity)
                rows[count] = (n2t_command_help){
                    .id = c->defaults.id, .description = c->description, .context = c->context};
            last = c;
            count++;
        }
        if (count > capacity) continue;
        n2t_command_help *row = &rows[count - 1];
        char key[N2T_CHORD_SIZE];
        n2t_chord_format(b->chord, key);
        snprintf(row->keys[row->count++], sizeof row->keys[0], "%s%s%s", b->suffix ? prefix_name : "",
                 b->suffix ? " then " : "", key);
    }
    return count;
}

static n2t_command_result result(n2t_command_route route, const command *c, const n2t_commands *r)
{
    return (n2t_command_result){route, c ? c->defaults.id : NULL, r->focus.session_id, r->focus.launch_id};
}

static n2t_command_result dismiss(n2t_commands *r, n2t_stop_choice choice)
{
    const command *stop = r->stop;
    r->stop = NULL;
    if (r->presented && choice == N2T_STOP_CONFIRM) return result(N2T_CMD_CONFIRMED, stop, r);
    return (n2t_command_result){0};
}

static n2t_command_result down(n2t_commands *r, n2t_command_event e, press *p)
{
    n2t_chord key = e.chord;
    if (r->stop) {
        enum { ESC = 41, NO = 17, YES = 28, ENTER = 40, KP_ENTER = 88, SPACE = 44,
               TAB = 43, LEFT = 80, RIGHT = 79 };
        r->pressed = N2T_STOP_NONE;
        if (key.key == ESC || (key.key == NO && !(key.mods & ~N2T_CHORD_SHIFT)))
            return dismiss(r, N2T_STOP_CANCEL);
        if (r->presented && key.key == YES && !(key.mods & ~N2T_CHORD_SHIFT))
            return dismiss(r, N2T_STOP_CONFIRM);
        if (!key.mods && r->presented) {
            if (key.key == ENTER || key.key == KP_ENTER || key.key == SPACE) return dismiss(r, r->choice);
            if (key.key == LEFT) r->choice = N2T_STOP_CANCEL;
            if (key.key == RIGHT) r->choice = N2T_STOP_CONFIRM;
            if (key.key == TAB)
                r->choice = r->choice == N2T_STOP_CANCEL ? N2T_STOP_CONFIRM : N2T_STOP_CANCEL;
        }
        return result(N2T_CMD_CONSUME, NULL, r);
    }
    bool modifier = e.usage >= 224 && e.usage <= 231;
    bool suffix = r->armed && !modifier;
    bool blocked = false;
    if (!modifier) r->armed = false;
    if (!modifier && !(r->editing && printable(key) && !suffix)) {
        const command *match = NULL;
        for (unsigned i = 0; i < r->length; i++) {
            const binding *b = &r->bindings[i];
            if (b->suffix != suffix) continue;
            if (b->usage && e.usage) {
                if (b->usage != e.usage || key.mods != b->chord.mods) continue;
            } else if (!matches(b, key, optional_mods(r, suffix)))
                continue;
            /* Even a fully covered suffix can make this event ambiguous. */
            if (b->denied || (!suffix && b->conflict)) {
                blocked = true;
                continue;
            }
            if (match && match != b->cmd) return result(N2T_CMD_CONSUME, NULL, r);
            match = b->cmd;
        }
        if (match == r->commands) {
            r->armed = true;
            r->started = e.ms;
            return result(N2T_CMD_CONSUME, NULL, r);
        }
        if (match) {
            if (is_stop(match->defaults.id)) {
                reset_prompt(r);
                memset(r->released, 0, sizeof r->released);
                /* The app still needs key-ups, but not stale text or repeats. */
                for (unsigned i = 0; i < 256; i++) {
                    press *held = &r->held[i];
                    bool release = held->pass || held->release_only;
                    *held = (press){.serial = held->serial, .release_only = release};
                }
                r->stop = match;
                return result(N2T_CMD_PROMPT, match, r);
            }
            if (match->repeatable) p->repeat = match;
            return result(N2T_CMD_INVOKE, match, r);
        }
    }
    p->pass = !r->modal && !blocked && !(suffix && r->picker) &&
              (!r->spectator || (r->private_editor && printable(key) && !suffix));
    return result(p->pass ? N2T_CMD_PASS : N2T_CMD_CONSUME, NULL, r);
}

n2t_command_result n2t_commands_event(n2t_commands *r, n2t_command_event e)
{
    const n2t_command_result consume = {0}, pass = {.route = N2T_CMD_PASS};
    if (!r->ready || e.epoch != r->focus.epoch) return consume;
    e.chord.mods &= 15;
    if (r->armed && e.ms >= r->started && e.ms - r->started > 3000) r->armed = false;
    if (e.type == N2T_CMD_BLUR) {
        blur(r);
        return pass;
    }
    if (e.type == N2T_CMD_CLOSE) {
        bool modal = r->stop != NULL;
        cancel(r);
        return modal ? consume : pass;
    }
    if (e.type == N2T_CMD_RESIZE || e.type == N2T_CMD_RENAME) {
        reset_prompt(r);
        return consume;
    }
    if (e.type == N2T_CMD_PRESENTED) {
        r->presented = r->stop != NULL;
        return consume;
    }
    if (e.type == N2T_CMD_POINTER_UP) {
        if (!r->stop) return r->modal || r->spectator ? consume : pass;
        if (e.hit && e.hit == r->pressed) return dismiss(r, e.hit);
        r->pressed = N2T_STOP_NONE;
        return consume;
    }
    if (e.type == N2T_CMD_POINTER || e.type == N2T_CMD_PREEDIT || (e.type == N2T_CMD_TEXT && !e.serial)) {
        r->armed = false;
        if (r->stop && e.type == N2T_CMD_POINTER && r->presented) r->pressed = e.hit;
        if (r->stop || r->modal || (r->spectator && !(r->private_editor && e.type != N2T_CMD_POINTER)))
            return consume;
        return pass;
    }
    if (!e.serial) return consume;
    press *p = NULL, *empty = NULL;
    for (unsigned i = 0; i < 256; i++) {
        if (r->held[i].serial == e.serial) p = &r->held[i];
        if (!empty && !r->held[i].serial) empty = &r->held[i];
    }
    if (e.type == N2T_CMD_TEXT) {
        if (r->stop) return consume;
        if (p) return p->pass ? pass : consume;
        /* shortcut: retain 256 passed releases, extend if transport delays exceed this window. */
        for (unsigned i = 0; i < 256; i++)
            if (r->released[i] == e.serial) return pass;
        return consume;
    }
    if (e.type == N2T_CMD_DOWN) {
        if (p || !empty) return consume;
        *empty = (press){.serial = e.serial};
        return down(r, e, empty);
    }
    if (!p) return consume;
    if (e.type == N2T_CMD_UP) {
        bool passed = p->pass || p->release_only;
        if (p->pass) r->released[r->next_release++ % 256] = e.serial;
        *p = (press){0};
        return passed ? pass : consume;
    }
    if (e.type != N2T_CMD_REPEAT || r->stop) return consume;
    if (p->pass) return pass;
    if (p->repeat) {
        for (unsigned i = 0; i < r->length; i++) {
            const binding *b = &r->bindings[i];
            if (b->cmd == p->repeat && !b->denied && !b->conflict && matches(b, e.chord, 0))
                return result(N2T_CMD_INVOKE, p->repeat, r);
        }
    }
    return consume;
}
