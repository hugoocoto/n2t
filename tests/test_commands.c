#undef NDEBUG
#include "n2t_commands.h"
#include "n2t_keys.h"
#include "n2t_draw.h"
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static n2t_commands *registry;
static n2t_command_focus focus;
static FILE *logfile;
static uint64_t serial, now;
static n2t_command_help rows[256];

static void setup(void)
{
    n2t_commands_free(registry);
    if (logfile) fclose(logfile);
    logfile = tmpfile();
    assert(logfile);
    registry = n2t_commands_new("studio", logfile);
    assert(registry);
    focus = (n2t_command_focus){.app = "term", .session_id = 12, .launch_id = 71, .epoch = 1};
    assert(!n2t_commands_resolve(registry, &focus));
}

static const n2t_command_help *row(const char *id)
{
    size_t n = n2t_commands_help(registry, rows, 256);
    assert(n == n2t_commands_help(registry, NULL, 0) && n <= 256);
    for (size_t i = 0; i < n; i++)
        if (!strcmp(id, rows[i].id)) return &rows[i];
    return NULL;
}

static void has(const char *id, const char *key)
{
    const n2t_command_help *h = row(id);
    assert(h && h->description[0]);
    for (size_t i = 0; i < h->count; i++)
        if (!strcmp(key, h->keys[i])) return;
    fprintf(stderr, "missing %s %s\n", id, key);
    abort();
}

static n2t_chord parse(const char *name)
{
    n2t_chord c;
    assert(n2t_chord_parse(name, &c));
    return c;
}

static n2t_command_result send_event(n2t_command_event_type type, uint64_t press, const char *key)
{
    n2t_command_event e = {.epoch = focus.epoch, .ms = now, .serial = press, .type = type};
    if (key) e.chord = parse(key);
    return n2t_commands_event(registry, e);
}

static n2t_command_result tap(const char *key)
{
    n2t_command_result r = send_event(N2T_CMD_DOWN, ++serial, key);
    assert(send_event(N2T_CMD_UP, serial, key).route ==
           (r.route == N2T_CMD_PASS ? N2T_CMD_PASS : N2T_CMD_CONSUME));
    return r;
}

static void invoke(const char *key, const char *id)
{
    n2t_command_result r = tap(key);
    assert(r.route == N2T_CMD_INVOKE && !strcmp(r.id, id));
}

static void arm(void) { assert(tap("Ctrl+Space").route == N2T_CMD_CONSUME); }

static void chords(void)
{
    const char *pairs[][2] = {{"C-Space", "Ctrl+Space"},
                              {"M-Left", "Alt+Left"},
                              {"C-b", "Ctrl+b"},
                              {"Shift+/", "?"},
                              {"Leader+?", "Leader+?"},
                              {"Shift+Left", "Shift+Left"},
                              {"Super+ALT+Ctrl+K", "Ctrl+Alt+Shift+Super+k"},
                              {"kpplus", "KPPlus"},
                              {"C--", "Ctrl+-"},
                              {"=", "="},
                              {"/", "/"},
                              {"F12", "F12"},
                              {"?", "?"}};
    for (size_t i = 0; i < sizeof pairs / sizeof *pairs; i++) {
        char buf[N2T_CHORD_SIZE];
        assert(n2t_chord_format(parse(pairs[i][0]), buf) && !strcmp(buf, pairs[i][1]));
    }
    const char *bad[] = {"", "Ctrl+", "F13", "C-Ctrl+x", "a b", "a\n", "Ctrl++", "?x", "KP9", " x", NULL};
    n2t_chord c;
    for (int i = 0; bad[i]; i++) assert(!n2t_chord_parse(bad[i], &c));
}

static void inventory(void)
{
    setup();
    has("desktop.help", "Ctrl+Space then ?");
    arm();
    invoke("s", "desktop.tree");
    arm();
    invoke("o", "desktop.overview");
    has("desktop.tab.next", "Ctrl+Space then Tab");
    has("desktop.tab.prev", "Ctrl+Space then Shift+Tab");
    has("desktop.persist", "Ctrl+Space then p");
    arm();
    assert(tap("n").route == N2T_CMD_PASS);
    arm();
    assert(tap("P").route == N2T_CMD_PASS);
    has("desktop.tab.9", "Ctrl+Space then 9");
    has("term.paste", "Ctrl+Shift+v");
    assert(!row("overview.left") && !row("image.left"));
    for (const n2t_mapping *m = leader_keys; m->keys; m++) {
        char key[] = {(char)m->key, 0};
        arm();
        n2t_command_result r = tap(!m->key ? m->keys : m->key == ' ' ? "Space" : key);
        assert(r.route == (m->action == CMD_STOP ? N2T_CMD_PROMPT : N2T_CMD_INVOKE));
        if (m->action == CMD_STOP) tap("Esc");
    }
    const char *apps[] = {"image", "pdf", "layout", "board", "demo", "files", "web", NULL};
    for (int i = 0; apps[i]; i++) {
        focus.app = apps[i];
        focus.epoch++;
        assert(!n2t_commands_resolve(registry, &focus));
        assert(!row("term.paste"));
        switch (i) {
        case 0:
            has("image.zoom_in", "KPPlus");
            invoke("KPMinus", "image.zoom_out");
            invoke("KP0", "image.reset");
            invoke("Esc", "image.quit");
            invoke("h", "image.left");
            break;
        case 1:
            invoke("PageDown", "pdf.page_down");
            invoke("Home", "pdf.first");
            break;
        case 2:
            invoke("9", "layout.tab.9");
            invoke("j", "layout.down");
            break;
        case 3:
            invoke("c", "board.clear");
            break;
        case 4:
            invoke("q", "demo.quit");
            break;
        case 5:
            invoke("Alt+Up", "files.parent");
            invoke("Ctrl+r", "files.reload");
            break;
        case 6:
            focus.prompt = true;
            assert(!n2t_commands_resolve(registry, &focus));
            invoke("Enter", "web.prompt.submit");
            invoke("Ctrl+u", "web.prompt.clear");
            break;
        }
    }
    focus = (n2t_command_focus){.component = "overview", .manageable = true, .session_id = 1, .launch_id = 2};
    assert(!n2t_commands_resolve(registry, &focus));
    for (const n2t_mapping *m = overview_keys; m->keys; m++) {
        char key[] = {(char)m->key, 0};
        assert(tap(key).route == (m->action == CMD_STOP ? N2T_CMD_PROMPT : N2T_CMD_INVOKE));
        if (m->action == CMD_STOP) tap("Esc");
    }
    arm();
    invoke("c", "desktop.tab.new");
    arm();
    invoke("f", "desktop.folders");
    arm();
    invoke("Space", "desktop.all");
    assert(!row("desktop.running"));
    invoke("Ctrl+f", "overview.search");
    invoke("Ctrl+j", "overview.down");
    invoke("Ctrl+p", "overview.up");
    invoke("F5", "picker.refresh");
    focus.component = "picker";
    focus.session_list = focus.accept_allowed = focus.editing = focus.configurable = true;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("desktop.tab.new") && !row("desktop.folders") && !row("desktop.all"));
    invoke("KPEnter", "picker.accept");
    invoke("Ctrl+k", "picker.up");
    invoke("Ctrl+n", "picker.down");
    invoke("PageUp", "picker.page_up");
    invoke("Ctrl+Shift+p", "picker.persist");
    invoke("Backspace", "picker.configure");
    focus.form = true;
    focus.configurable = false;
    assert(!n2t_commands_resolve(registry, &focus));
    invoke("Shift+Tab", "picker.prev_field");
    invoke("Ctrl+j", "picker.next_field");
    invoke("Backspace", "search.backspace");
    invoke("Ctrl+w", "search.delete_word");
    invoke("Ctrl+v", "search.paste");
    invoke("Ctrl+a", "search.home");
    invoke("End", "search.end");
}

static void config(void)
{
    setup();
    assert(n2t_commands_load(registry, "return {leader='Ctrl+Shift+Space'}", NULL, NULL));
    assert(!n2t_commands_resolve(registry, &focus));
    const char *pairs[][2] = {{"Tab", "desktop.tab.next"}, {"Shift+Tab", "desktop.tab.prev"},
                              {"c", "desktop.tab.new"}, {"C", "desktop.window.new"},
                              {"d", "desktop.detach"}, {"D", "desktop.tab.detach"}};
    for (size_t i = 0; i < sizeof pairs / sizeof *pairs; ++i) {
        assert(tap("Ctrl+Shift+Space").route == N2T_CMD_CONSUME);
        invoke(pairs[i][0], pairs[i][1]);
    }

    assert(n2t_commands_load(registry,
                             "local Config = {leader='C-b',prefix='M-z',mappings={"
                             "['desktop.tab.new']='t',['desktop.help']={'?','F1'},"
                             "['overview.move_left']={'Shift+Left','Alt+h'},"
                             "['overview.persist']=false,['term.paste']=''}} return Config",
                             NULL, "C-d"));
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("term.paste") && tap("Ctrl+Shift+v").route == N2T_CMD_PASS);
    has("desktop.tab.new", "Ctrl+b then t");
    has("desktop.window.new", "Ctrl+b then Shift+c");
    assert(row("desktop.help")->count == 2);
    tap("C-b");
    invoke("Ctrl+t", "desktop.tab.new");
    tap("C-b");
    assert(tap("c").route == N2T_CMD_PASS);
    tap("C-b");
    invoke("?", "desktop.help");
    tap("C-b");
    invoke("F1", "desktop.help");
    focus.component = "overview";
    focus.app = NULL;
    focus.manageable = true;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("overview.persist"));
    invoke("Shift+Left", "overview.move_left");
    invoke("Alt+h", "overview.move_left");
    const char *bad[] = {"return false",
                         "return {leader=true}",
                         "return {mappings=4}",
                         "return {mappings={['desktop.help']={[2]='x'}}}",
                         "return {mappings={['desktop.help']={'x',a='x'}}}",
                         "return {mappings={['desktop.help']={'?','Shift+/'}}}",
                         "return {mappings={['desktop.help']={''}}}",
                         "return {mappings={['desktop.help']={}}}",
                         "return {mappings={['desktop.help']=123}}",
                         "return {mappings={['desktop.help']='Leader+x'}}",
                         "return {mappings={['desktop.help']='x\\0y'}}",
                         "return {mappings={['desktop.leader']='x'}}",
                         "return {mappings={['bad..id']='x'}}",
                         "error('fail')",
                         NULL};
    for (int i = 0; bad[i]; i++) {
        assert(!n2t_commands_load(registry, bad[i], NULL, NULL));
        has("desktop.help", "Ctrl+b then F1");
    }
    assert(n2t_commands_load(registry, "return {leader=false,prefix='C-d'}", NULL, "C-z"));
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("desktop.help") && !row("desktop.leader") && tap("?").route == N2T_CMD_PASS);
    assert(n2t_commands_load(registry, "return {leader=''}", NULL, "C-z"));
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("desktop.help") && !row("desktop.leader"));
    assert(n2t_commands_load(registry, "return {prefix='M-b'}", NULL, "C-z"));
    assert(!n2t_commands_resolve(registry, &focus));
    has("desktop.help", "Alt+b then ?");
    assert(n2t_commands_load(registry, "return {leader=''}", "C-x", "C-z"));
    assert(!n2t_commands_resolve(registry, &focus));
    has("desktop.help", "Ctrl+x then ?");
    assert(n2t_commands_load(registry, NULL, NULL, "C-z"));
    assert(!n2t_commands_resolve(registry, &focus));
    has("desktop.help", "Ctrl+z then ?");
}

static void expect_diagnostic(const char *expected)
{
    char line[256];
    assert(fgets(line, sizeof line, logfile) && !strcmp(line, expected));
}

static void conflicts(void)
{
    setup();
    focus.app = NULL;
    focus.component = "overview";
    focus.manageable = true;
    assert(n2t_commands_load(
        registry,
        "return {mappings={"
        "['overview.move_right']='Shift+Left',['overview.move_left']={'Shift+Left','Alt+h'},"
        "['overview.up']='j',['overview.down']='k'}}",
        NULL, NULL));
    assert(n2t_commands_resolve(registry, &focus) == 1);
    assert(!row("overview.move_right") && row("overview.move_left")->count == 1);
    assert(tap("Shift+Left").route == N2T_CMD_CONSUME);
    invoke("Alt+h", "overview.move_left");
    invoke("j", "overview.up");
    invoke("k", "overview.down");
    assert(n2t_commands_load(registry,
                             "return {mappings={['desktop.tab.next']='Ctrl+?',"
                             "['desktop.help']={'Shift+/','F1'},['player.play']='Space'}}",
                             NULL, NULL));
    assert(n2t_commands_resolve(registry, &focus) == 1);
    rewind(logfile);
    expect_diagnostic("studio overview Shift+Left overview.move_left overview.move_right\n");
    expect_diagnostic("studio unresolved player.play\n");
    expect_diagnostic("studio leader Ctrl+? desktop.help desktop.tab.next\n");
    fseek(logfile, 0, SEEK_END);
    assert(!row("desktop.tab.next"));
    has("desktop.help", "Ctrl+Space then ?");
    has("desktop.help", "Ctrl+Space then F1");
    arm();
    invoke("?", "desktop.help");
    arm();
    invoke("F1", "desktop.help");
    arm();
    assert(send_event(N2T_CMD_DOWN, ++serial, "Ctrl+?").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_REPEAT, serial, "Ctrl+?").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_TEXT, serial, NULL).route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_UP, serial, NULL).route == N2T_CMD_CONSUME);
    n2t_command_spec s = {
        .id = "player.play", .description = "Play", .context = "app:player", .available = true};
    assert(n2t_commands_register(registry, &s));
    assert(!n2t_commands_register(registry, &s));
    s.id = "other.play";
    s.context = "app:other";
    s.shortcuts[0] = "Space";
    assert(n2t_commands_register(registry, &s));
    s.id = "extra.global";
    s.context = "global";
    s.shortcuts[0] = "F5";
    assert(n2t_commands_register(registry, &s));
    assert(n2t_commands_available(registry, "desktop.tab.next", false));
    assert(n2t_commands_resolve(registry, &focus) == 1);
    assert(!row("picker.refresh") && !row("extra.global"));
    focus.component = NULL;
    focus.app = "player";
    assert(!n2t_commands_resolve(registry, &focus));
    invoke("F5", "extra.global");
    invoke("Space", "player.play");
    assert(!row("other.play"));
    focus.app = "other";
    assert(!n2t_commands_resolve(registry, &focus));
    invoke("Space", "other.play");
    assert(!row("player.play"));
    assert(n2t_commands_load(registry, "return {leader='Space'}", NULL, NULL));
    assert(n2t_commands_resolve(registry, &focus) == 1);
    assert(!row("desktop.help") && tap("Space").route == N2T_CMD_CONSUME);
    focus.app = "image";
    n2t_chord layout[256] = {0};
    layout[11] = parse("z");
    focus.layout = layout;
    assert(!n2t_commands_resolve(registry, &focus));
    has("image.left", "z");
    n2t_command_event event = {.epoch = focus.epoch, .serial = ++serial, .usage = 11, .chord = parse("z")};
    assert(!strcmp(n2t_commands_event(registry, event).id, "image.left"));
    assert(n2t_commands_load(registry, "return {leader='z'}", NULL, NULL));
    assert(n2t_commands_resolve(registry, &focus) == 1);
    assert(!row("desktop.help"));
    has("image.left", "Left");
}

static void leader_conflicts(void)
{
    setup();
    const char *prefix = "Ctrl+Alt+Space";
    assert(n2t_commands_load(registry,
                             "return {mappings={['desktop.help']='Ctrl+z',['desktop.tab.next']='Alt+z'}}",
                             prefix, NULL));
    assert(n2t_commands_resolve(registry, &focus) == 1);
    has("desktop.help", "Ctrl+Alt+Space then Ctrl+z");
    has("desktop.tab.next", "Ctrl+Alt+Space then Alt+z");
    tap(prefix);
    invoke("Ctrl+z", "desktop.help");
    tap(prefix);
    invoke("Alt+z", "desktop.tab.next");
    tap(prefix);
    assert(tap("Ctrl+Alt+z").route == N2T_CMD_CONSUME);

    assert(n2t_commands_available(registry, "desktop.tab.next", false));
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("desktop.tab.next"));
    tap(prefix);
    invoke("Ctrl+Alt+z", "desktop.help");
    tap(prefix);
    assert(tap("Alt+z").route == N2T_CMD_CONSUME);
    rewind(logfile);
    expect_diagnostic("studio leader Ctrl+Alt+z desktop.help desktop.tab.next\n");
    assert(fgetc(logfile) == EOF);

    setup();
    assert(n2t_commands_load(registry, "return {mappings={['desktop.help']={'z','C-z'}}}", prefix, NULL));
    assert(!n2t_commands_resolve(registry, &focus));
    assert(row("desktop.help")->count == 2);
    tap(prefix);
    invoke("Ctrl+z", "desktop.help");
    assert(n2t_commands_load(registry, "return {mappings={['desktop.help']={'z','C-z'},"
                                       "['desktop.tab.next']='Ctrl+z'}}", prefix, NULL));
    assert(n2t_commands_resolve(registry, &focus) == 2);
    assert(!row("desktop.tab.next") && row("desktop.help")->count == 1);
    has("desktop.help", "Ctrl+Alt+Space then z");
    tap(prefix);
    invoke("Alt+z", "desktop.help");
    tap(prefix);
    assert(tap("Ctrl+z").route == N2T_CMD_CONSUME);
    tap(prefix);
    assert(tap("Ctrl+Alt+z").route == N2T_CMD_CONSUME);
    rewind(logfile);
    expect_diagnostic("studio leader Ctrl+Alt+z desktop.help desktop.tab.next\n");
    expect_diagnostic("studio leader Ctrl+z desktop.help desktop.tab.next\n");
    assert(fgetc(logfile) == EOF);
}

static void input(void)
{
    setup();
    arm();
    now += 3000;
    invoke("c", "desktop.tab.new");
    arm();
    now += 3001;
    assert(tap("c").route == N2T_CMD_PASS);
    arm();
    send_event(N2T_CMD_BLUR, 0, NULL);
    assert(tap("c").route == N2T_CMD_PASS);
    arm();
    send_event(N2T_CMD_POINTER, 0, NULL);
    assert(tap("c").route == N2T_CMD_PASS);
    arm();
    send_event(N2T_CMD_PREEDIT, 0, NULL);
    assert(tap("c").route == N2T_CMD_PASS);
    arm();
    assert(send_event(N2T_CMD_TEXT, 0, NULL).route == N2T_CMD_PASS);
    assert(tap("c").route == N2T_CMD_PASS);
    uint64_t held = ++serial;
    assert(send_event(N2T_CMD_DOWN, held, "C-Space").route == N2T_CMD_CONSUME);
    now += 2000;
    assert(send_event(N2T_CMD_REPEAT, held, "C-Space").route == N2T_CMD_CONSUME);
    now += 1001;
    assert(tap("c").route == N2T_CMD_PASS);
    assert(send_event(N2T_CMD_UP, held, NULL).route == N2T_CMD_CONSUME);
    arm();
    assert(send_event(N2T_CMD_TEXT, serial, NULL).route == N2T_CMD_CONSUME);
    held = ++serial;
    assert(send_event(N2T_CMD_DOWN, held, "Ctrl+?").route == N2T_CMD_INVOKE);
    assert(send_event(N2T_CMD_REPEAT, held, "Ctrl+?").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_UP, held, NULL).route == N2T_CMD_CONSUME);
    now += 9000;
    assert(send_event(N2T_CMD_TEXT, held, NULL).route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_TEXT, 0, NULL).route == N2T_CMD_PASS);
    assert(send_event(N2T_CMD_REPEAT, held, "?").route == N2T_CMD_CONSUME);
    held = ++serial;
    assert(send_event(N2T_CMD_DOWN, held, "a").route == N2T_CMD_PASS);
    assert(send_event(N2T_CMD_REPEAT, held, "a").route == N2T_CMD_PASS);
    assert(send_event(N2T_CMD_UP, held, NULL).route == N2T_CMD_PASS);
    assert(send_event(N2T_CMD_TEXT, held, NULL).route == N2T_CMD_PASS);
    arm();
    focus.epoch++;
    focus.app = NULL;
    focus.component = "overview";
    assert(!n2t_commands_resolve(registry, &focus));
    assert(tap("c").route == N2T_CMD_PASS);
    invoke("/", "overview.search");
    focus.editing = true;
    assert(n2t_commands_load(registry, "return {leader='h',mappings={['overview.left']='l'}}", NULL, NULL));
    assert(!n2t_commands_resolve(registry, &focus));
    assert(send_event(N2T_CMD_TEXT, serial, NULL).route == N2T_CMD_CONSUME);
    assert(!row("desktop.help"));
    for (const char *s = "hjkl/pdxrH"; *s; s++) {
        char key[] = {*s, 0};
        assert(tap(key).route == N2T_CMD_PASS);
        assert(send_event(N2T_CMD_TEXT, serial, NULL).route == N2T_CMD_PASS);
    }
    assert(tap("Space").route == N2T_CMD_PASS);
    assert(n2t_commands_load(registry, "return {leader='KPPlus',mappings={['overview.stop']='KP0'}}",
                             NULL, NULL));
    focus.manageable = true;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(tap("KPPlus").route == N2T_CMD_PASS);
    assert(tap("KP0").route == N2T_CMD_PASS);
    invoke("Left", "search.left");
    invoke("Esc", "picker.cancel");
}

static void modes(void)
{
    setup();
    focus.app = "files";
    focus.editing = true;
    focus.epoch++;
    assert(!n2t_commands_resolve(registry, &focus));
    invoke("Ctrl+u", "files.clear");
    invoke("Ctrl+w", "files.delete_word");
    invoke("Esc", "files.cancel");
    assert(tap("j").route == N2T_CMD_PASS);
    focus.app = "web";
    focus.prompt = focus.private_ui = focus.read_only = true;
    focus.epoch++;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("web.prompt.submit") && !row("search.left"));
    assert(tap("a").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_TEXT, 0, NULL).route == N2T_CMD_CONSUME);

    n2t_command_spec dismiss = {.id = "help.dismiss",
                                .context = "modal",
                                .description = "Dismiss",
                                .shortcuts = {"Esc", "q"},
                                .available = true,
                                .read_only_allowed = true};
    assert(n2t_commands_register(registry, &dismiss));
    focus = (n2t_command_focus){.epoch = 5, .component = "modal"};
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("desktop.help"));
    invoke("Esc", "help.dismiss");
    assert(tap("x").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_TEXT, 0, NULL).route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_POINTER, 0, NULL).route == N2T_CMD_CONSUME);

    focus.component = "overview";
    focus.epoch++;
    assert(!n2t_commands_resolve(registry, &focus));
    n2t_command_event stale = {.epoch = 5, .serial = ++serial, .chord = parse("j")};
    assert(n2t_commands_event(registry, stale).route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_DOWN, ++serial, "j").route == N2T_CMD_INVOKE);
    assert(send_event(N2T_CMD_REPEAT, serial, "j").route == N2T_CMD_INVOKE);
    n2t_command_event locked = {.type = N2T_CMD_REPEAT, .epoch = focus.epoch, .serial = serial,
                                .chord = parse("j")};
    locked.chord.mods |= 32;
    assert(n2t_commands_event(registry, locked).route == N2T_CMD_INVOKE);
    assert(send_event(N2T_CMD_UP, serial, "j").route == N2T_CMD_CONSUME);
    arm();
    n2t_command_event modifier = {.epoch = focus.epoch, .serial = ++serial, .ms = now, .usage = 228};
    assert(n2t_commands_event(registry, modifier).route == N2T_CMD_PASS);
    invoke("C-?", "desktop.help");
}

static void prompt_stop(void)
{
    arm();
    n2t_command_result r = tap("x");
    assert(r.route == N2T_CMD_PROMPT && r.session_id == 12 && r.launch_id == 71);
    send_event(N2T_CMD_PRESENTED, 0, NULL);
}

static uint64_t picker_stop_with_ctrl(void)
{
    n2t_command_event ctrl = {.epoch = focus.epoch, .serial = ++serial, .usage = 224};
    assert(n2t_commands_event(registry, ctrl).route == N2T_CMD_PASS);
    n2t_command_result stop = tap("Ctrl+Delete");
    assert(stop.route == N2T_CMD_PROMPT && !strcmp(stop.id, "picker.stop"));
    assert(n2t_commands_stop_choice(registry) == N2T_STOP_CANCEL);
    return ctrl.serial;
}

static void stop_releases(void)
{
    setup();
    focus.app = NULL;
    focus.component = "picker";
    focus.session_list = focus.manageable = true;
    assert(!n2t_commands_resolve(registry, &focus));
    uint64_t ctrl = picker_stop_with_ctrl();
    assert(tap("y").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_PASS);
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_CONSUME);
    assert(tap("Esc").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_TEXT, ctrl, NULL).route == N2T_CMD_CONSUME);

    assert(tap("a").route == N2T_CMD_PASS);
    uint64_t released = serial;
    uint64_t down = ++serial;
    assert(send_event(N2T_CMD_DOWN, down, "Down").route == N2T_CMD_INVOKE);
    ctrl = picker_stop_with_ctrl();
    assert(send_event(N2T_CMD_REPEAT, ctrl, NULL).route == N2T_CMD_CONSUME);
    assert(tap("Esc").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_TEXT, released, NULL).route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_REPEAT, down, "Down").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_UP, down, NULL).route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_REPEAT, ctrl, NULL).route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_TEXT, ctrl, NULL).route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_PASS);
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_CONSUME);

    ctrl = picker_stop_with_ctrl();
    assert(tap("Esc").route == N2T_CMD_CONSUME);
    assert(tap("Ctrl+Delete").route == N2T_CMD_PROMPT);
    send_event(N2T_CMD_RESIZE, 0, NULL);
    send_event(N2T_CMD_RENAME, 0, NULL);
    send_event(N2T_CMD_PRESENTED, 0, NULL);
    n2t_command_event click = {.epoch = focus.epoch, .type = N2T_CMD_POINTER, .hit = N2T_STOP_CANCEL};
    assert(n2t_commands_event(registry, click).route == N2T_CMD_CONSUME);
    click.type = N2T_CMD_POINTER_UP;
    assert(n2t_commands_event(registry, click).route == N2T_CMD_CONSUME);
    assert(n2t_commands_stop_choice(registry) == N2T_STOP_NONE);
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_PASS);

    ctrl = picker_stop_with_ctrl();
    send_event(N2T_CMD_BLUR, 0, NULL);
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_CONSUME);
    assert(tap("Esc").route == N2T_CMD_CONSUME);
    ctrl = picker_stop_with_ctrl();
    send_event(N2T_CMD_CLOSE, 0, NULL);
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_CONSUME);
    ctrl = picker_stop_with_ctrl();
    focus.epoch++;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_CONSUME);
    ctrl = picker_stop_with_ctrl();
    focus.launch_id++;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_CONSUME);
    ctrl = picker_stop_with_ctrl();
    focus.read_only = true;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(send_event(N2T_CMD_UP, ctrl, NULL).route == N2T_CMD_CONSUME);
}

static void stop_and_access(void)
{
    setup();
    n2t_command_event click = {.epoch = focus.epoch, .type = N2T_CMD_POINTER, .hit = N2T_STOP_CONFIRM};
    n2t_command_event release = click;
    release.type = N2T_CMD_POINTER_UP;
    arm();
    assert(tap("x").route == N2T_CMD_PROMPT);
    assert(n2t_commands_event(registry, click).route == N2T_CMD_CONSUME);
    send_event(N2T_CMD_PRESENTED, 0, NULL);
    assert(n2t_commands_event(registry, release).route == N2T_CMD_CONSUME);
    const n2t_command_event_type resets[] = {N2T_CMD_BLUR, N2T_CMD_RESIZE, N2T_CMD_RENAME};
    for (size_t i = 0; i < sizeof resets / sizeof *resets; i++) {
        tap("Right");
        assert(n2t_commands_stop_choice(registry) == N2T_STOP_CONFIRM);
        assert(n2t_commands_event(registry, click).route == N2T_CMD_CONSUME);
        send_event(resets[i], 0, NULL);
        assert(n2t_commands_stop_choice(registry) == N2T_STOP_CANCEL);
        assert(tap("y").route == N2T_CMD_CONSUME);
        send_event(N2T_CMD_PRESENTED, 0, NULL);
        assert(n2t_commands_event(registry, release).route == N2T_CMD_CONSUME);
    }
    assert(n2t_commands_event(registry, click).route == N2T_CMD_CONSUME);
    release.hit = N2T_STOP_CANCEL;
    assert(n2t_commands_event(registry, release).route == N2T_CMD_CONSUME);
    release.hit = N2T_STOP_CONFIRM;
    assert(n2t_commands_event(registry, release).route == N2T_CMD_CONSUME);
    assert(n2t_commands_event(registry, click).route == N2T_CMD_CONSUME);
    assert(n2t_commands_event(registry, release).route == N2T_CMD_CONFIRMED);
    assert(n2t_commands_stop_choice(registry) == N2T_STOP_NONE);
    prompt_stop();
    assert(tap("Enter").route == N2T_CMD_CONSUME);
    assert(tap("y").route == N2T_CMD_PASS);
    prompt_stop();
    tap("Right");
    assert(tap("Enter").route == N2T_CMD_CONFIRMED);
    prompt_stop();
    tap("Tab");
    assert(tap("KPEnter").route == N2T_CMD_CONFIRMED);
    prompt_stop();
    tap("Right");
    tap("Left");
    assert(tap("Space").route == N2T_CMD_CONSUME);
    assert(tap("y").route == N2T_CMD_PASS);
    prompt_stop();
    tap("Ctrl+Esc");
    assert(tap("y").route == N2T_CMD_PASS);
    prompt_stop();
    assert(send_event(N2T_CMD_RESIZE, 0, NULL).route == N2T_CMD_CONSUME);
    assert(tap("y").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_CLOSE, 0, NULL).route == N2T_CMD_CONSUME);
    prompt_stop();
    tap("n");
    assert(tap("y").route == N2T_CMD_PASS);
    arm();
    tap("x");
    assert(send_event(N2T_CMD_DOWN, ++serial, "y").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_TEXT, 0, NULL).route == N2T_CMD_CONSUME);
    send_event(N2T_CMD_PRESENTED, 0, NULL);
    assert(send_event(N2T_CMD_REPEAT, serial, "y").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_UP, serial, "y").route == N2T_CMD_CONSUME);
    assert(tap("Ctrl+y").route == N2T_CMD_CONSUME);
    n2t_command_result result = tap("Y");
    assert(result.route == N2T_CMD_CONFIRMED && result.launch_id == 71 && result.session_id == 12 &&
           !strcmp(result.id, "desktop.stop"));
    assert(tap("y").route == N2T_CMD_PASS);
    prompt_stop();
    focus.launch_id++;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(tap("y").route == N2T_CMD_PASS);
    focus.launch_id--;
    assert(!n2t_commands_resolve(registry, &focus));
    prompt_stop();
    focus.target_read_only = focus.private_ui = true;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(tap("y").route == N2T_CMD_CONSUME);
    const char *ids[] = {"desktop.persist", "desktop.stop",
                         "desktop.detach",  "desktop.tab.detach",
                         "desktop.tab.new", "term.paste",
                         "desktop.folders", "desktop.all",
                         "overview.stop",   "overview.persist",
                         "overview.rename", "overview.detach",
                         "picker.persist",  "picker.stop",
                         "search.paste",    NULL};
    for (int i = 0; ids[i]; i++) assert(!row(ids[i]));
    arm();
    invoke("?", "desktop.help");
    const char *suffixes[] = {"p", "x", "d", "D", "c", "w", NULL};
    for (int i = 0; suffixes[i]; i++) {
        arm();
        assert(tap(suffixes[i]).route == N2T_CMD_CONSUME);
    }
    assert(send_event(N2T_CMD_TEXT, 0, NULL).route == N2T_CMD_CONSUME);
    focus.target_read_only = false;
    focus.read_only = focus.manageable = true;
    focus.component = "overview";
    focus.app = NULL;
    assert(!n2t_commands_resolve(registry, &focus));
    for (int i = 0; ids[i]; i++) assert(!row(ids[i]));
    invoke("j", "overview.down");
    assert(tap("r").route == N2T_CMD_CONSUME && tap("x").route == N2T_CMD_CONSUME);
    assert(n2t_commands_load(registry, "return {mappings={['overview.stop']='F1',"
                                       "['overview.rename']='j'}}", NULL, NULL));
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!row("overview.stop") && !row("overview.rename"));
    assert(tap("F1").route == N2T_CMD_CONSUME);
    invoke("j", "overview.down");
    focus.editing = true;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(tap("r").route == N2T_CMD_PASS && !row("search.paste"));
    assert(tap("Ctrl+v").route == N2T_CMD_CONSUME);
    focus.private_ui = false;
    assert(!n2t_commands_resolve(registry, &focus));
    assert(!n2t_commands_help(registry, NULL, 0));
    assert(tap("j").route == N2T_CMD_CONSUME);
    assert(send_event(N2T_CMD_CLOSE, 0, NULL).route == N2T_CMD_PASS);
}

static void frame(int fd, uint16_t op, uint32_t target, const uint8_t *data, int len)
{
    uint8_t header[N2T_HEADER_SIZE];
    n2t_header h = {len, op, 0, target};
    assert(len >= 0 && n2t_encode_header(header, sizeof header, &h) == (int)sizeof header);
    assert(write(fd, header, sizeof header) == (ssize_t)sizeof header);
    if (len) assert(write(fd, data, len) == len);
}

static void handshake(int pair[2], uint64_t caps)
{
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    struct timeval timeout = {.tv_sec = 5};
    assert(!setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout));
    uint8_t buf[64];
    n2t_hello_ack ack = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR, caps,
                         N2T_CLIENT_ROLE_PLUGIN, 1};
    frame(pair[0], N2T_OP_HELLO_ACK, 0, buf, n2t_encode_hello_ack(buf, sizeof buf, &ack));
    n2t_capabilities peer = {caps, 65536};
    frame(pair[0], N2T_OP_CAPABILITIES, 0, buf, n2t_encode_capabilities(buf, sizeof buf, &peer));
}

static int receive_frame(int fd, uint16_t op, uint8_t *buf, size_t capacity)
{
    n2t_header h;
    do {
        assert(recv(fd, buf, N2T_HEADER_SIZE, MSG_WAITALL) == N2T_HEADER_SIZE);
        assert(n2t_decode_header(&h, buf, N2T_HEADER_SIZE) == N2T_HEADER_SIZE);
        assert(h.payload_len <= capacity);
        assert(recv(fd, buf, h.payload_len, MSG_WAITALL) == h.payload_len);
    } while (h.opcode != op);
    return h.payload_len;
}

static void check_draw(int fd, const char *title)
{
    uint8_t buf[65536];
    int len = receive_frame(fd, N2T_OP_DRAW_LIST, buf, sizeof buf);
    n2t_draw_iter it;
    n2t_draw_command cmd;
    assert(!n2t_draw_iter_init(&it, buf, len));
    int rc;
    bool found = false;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
        if (cmd.header.opcode != N2T_DRAW_TEXT_RUN) continue;
        n2t_string text = cmd.body.text_run.text;
        assert(title);
        if (text.len >= strlen(title) && !memcmp(text.data, title, strlen(title))) found = true;
    }
    assert(!rc && found == (title != NULL));
}

static void overlays(void)
{
    int ui[2], manager[2];
    uint8_t buf[512], row[512], uuid[16] = {[6] = 0x40, [8] = 0x80};
    char name[258], command[1024], title[320];
    memset(name, 'a', 255);
    strcpy(name + 255, "é");
    handshake(manager, N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_MANAGE);
    n2t_managed_info info = {.session_id = 7, .launch_id = {uuid, 16}, .managed = 1,
                             .name = {name, strlen(name)}, .plugin_id = {"term", 4}};
    int n = n2t_encode_managed_info(row, sizeof row, &info);
    assert(n > 0);
    n2t_session_snapshot snapshot = {1, {row, n}};
    frame(manager[0], N2T_OP_SESSION_SNAPSHOT, 0, buf,
          n2t_encode_session_snapshot(buf, sizeof buf, &snapshot));
    handshake(ui, N2T_CAP_DRAW_LIST);
    n2t_surface_create surface = {2, 120, 40, 1};
    frame(ui[0], N2T_OP_SURFACE_CREATE, 1, buf, n2t_encode_surface_create(buf, sizeof buf, &surface));
    snprintf(command, sizeof command, "XDG_CONFIG_HOME= HOME= N2T_TERM_CELL_W=10 N2T_TERM_CELL_H=20 "
             "\"" COMMANDS_BIN "\" --session 1 "
             "--fd %d --manager-fd %d --target 7 --launch-id 00000000000040008000000000000000",
             ui[1], manager[1]);
    FILE *child = popen(command, "r");
    assert(child);
    close(ui[1]);
    close(manager[1]);
    check_draw(ui[0], NULL);
    n2t_key_event key = {44, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS};
    frame(ui[0], N2T_OP_KEY_EVENT, 2, buf, n2t_encode_key_event(buf, sizeof buf, &key));
    key = (n2t_key_event){27, 0, N2T_KEY_ACTION_PRESS};
    frame(ui[0], N2T_OP_KEY_EVENT, 2, buf, n2t_encode_key_event(buf, sizeof buf, &key));
    check_draw(ui[0], "Resize to confirm");
    n2t_frame_ack ack = {2, 1};
    frame(ui[0], N2T_OP_FRAME_ACK, 2, buf, n2t_encode_frame_ack(buf, sizeof buf, &ack));
    key = (n2t_key_event){28, 0, N2T_KEY_ACTION_PRESS};
    frame(ui[0], N2T_OP_KEY_EVENT, 2, buf, n2t_encode_key_event(buf, sizeof buf, &key));
    n2t_resize_event expand = {8192, 600, 1};
    frame(ui[0], N2T_OP_RESIZE_EVENT, 2, buf, n2t_encode_resize_event(buf, sizeof buf, &expand));
    snprintf(title, sizeof title, "Stop %s (#7) for all viewers?", name);
    check_draw(ui[0], title);
    expand.width = 800;
    frame(ui[0], N2T_OP_RESIZE_EVENT, 2, buf, n2t_encode_resize_event(buf, sizeof buf, &expand));
    snprintf(title, sizeof title, "Stop %.50s… (#7) for all viewers?", name);
    check_draw(ui[0], title);
    key.action = N2T_KEY_ACTION_RELEASE;
    frame(ui[0], N2T_OP_KEY_EVENT, 2, buf, n2t_encode_key_event(buf, sizeof buf, &key));
    ack.sequence = 4;
    frame(ui[0], N2T_OP_FRAME_ACK, 2, buf, n2t_encode_frame_ack(buf, sizeof buf, &ack));
    key.action = N2T_KEY_ACTION_PRESS;
    frame(ui[0], N2T_OP_KEY_EVENT, 2, buf, n2t_encode_key_event(buf, sizeof buf, &key));
    n = receive_frame(manager[0], N2T_OP_SESSION_STOP, buf, sizeof buf);
    n2t_session_stop stop;
    assert(n2t_decode_session_stop(&stop, buf, n) == n && stop.session_id == 7 &&
           stop.launch_id.len == sizeof uuid && !memcmp(stop.launch_id.data, uuid, sizeof uuid));
    frame(ui[0], N2T_OP_SURFACE_DESTROY, 2, NULL, 0);
    assert(!pclose(child));
    close(ui[0]);
    close(manager[0]);

    handshake(manager, N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_MANAGE);
    n2t_mgmt_error denied = {1, N2T_OP_SESSION_WATCH, N2T_MGMT_CODE_DENIED, {"peer message", 12}};
    frame(manager[0], N2T_OP_MGMT_ERROR, 0, buf, n2t_encode_mgmt_error(buf, sizeof buf, &denied));
    handshake(ui, N2T_CAP_DRAW_LIST);
    snprintf(command, sizeof command, "XDG_CONFIG_HOME= HOME= \"" COMMANDS_BIN "\" --session 1 "
             "--fd %d --manager-fd %d --target 7 --launch-id 00000000000040008000000000000000 2>&1",
             ui[1], manager[1]);
    child = popen(command, "r");
    assert(child);
    close(ui[1]);
    close(manager[1]);
    char diagnostic[256] = {0};
    assert(fread(diagnostic, 1, sizeof diagnostic - 1, child) && feof(child));
    snprintf(title, sizeof title, "Session request failed (code %u)", (unsigned)denied.code);
    assert(strstr(diagnostic, title) && !strstr(diagnostic, "peer message"));
    int status = pclose(child);
    assert(status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 1);
    close(ui[0]);
    close(manager[0]);

    handshake(ui, N2T_CAP_DRAW_LIST);
    surface = (n2t_surface_create){2, 960, 600, 1};
    frame(ui[0], N2T_OP_SURFACE_CREATE, 1, buf, n2t_encode_surface_create(buf, sizeof buf, &surface));
    snprintf(command, sizeof command, "XDG_CONFIG_HOME= HOME= \"" COMMANDS_BIN "\" --session 1 "
             "--fd %d --route <<'EOF'\nkey Space 1 1 0\nkey ? 0 1 0\nkey q 0 1 0\nquit\nEOF", ui[1]);
    child = popen(command, "r");
    assert(child);
    close(ui[1]);
    check_draw(ui[0], NULL);
    check_draw(ui[0], "Commands ");
    check_draw(ui[0], NULL);
    char output[128] = {0};
    assert(fread(output, 1, sizeof output, child) < sizeof output && !pclose(child));
    assert(!strcmp(output, "consume\nhelp 1\nhelp 0\nconsume\n"));
    close(ui[0]);

    handshake(ui, N2T_CAP_DRAW_LIST);
    frame(ui[0], N2T_OP_SURFACE_CREATE, 1, buf, n2t_encode_surface_create(buf, sizeof buf, &surface));
    snprintf(command, sizeof command, "XDG_CONFIG_HOME= HOME= \"" COMMANDS_BIN "\" --session 1 "
             "--fd %d --route >/dev/null", ui[1]);
    child = popen(command, "w");
    assert(child);
    close(ui[1]);
    assert(fprintf(child, "%-4096s\n%-8193s\nkey Space 1 1 0\nkey ? 0 1 0\nkey q",
                   "text a", "quit") > 0 && !fflush(child));
    check_draw(ui[0], NULL);
    check_draw(ui[0], "Commands ");
    n2t_resize_event resize = {800, 480, 1};
    frame(ui[0], N2T_OP_RESIZE_EVENT, 2, buf, n2t_encode_resize_event(buf, sizeof buf, &resize));
    check_draw(ui[0], "Commands ");
    assert(fputs(" 0 1 0\nkey", child) >= 0 && !fflush(child));
    check_draw(ui[0], NULL);
    frame(ui[0], N2T_OP_SURFACE_DESTROY, 2, NULL, 0);
    assert(!pclose(child));
    close(ui[0]);
}

static void routing(void)
{
    FILE *child = popen(
        "XDG_CONFIG_HOME= HOME= \"" COMMANDS_BIN "\" --route <<'EOF'\n"
        "key Space 1 1 0\nkey Space 1 0 0\nkey ? 0 1 0\nkey ? 0 0 0\n"
        "key a 0 1 0\ntext a\nkey a 0 0 0\n"
        "key 44 1 1 0\nkey 44 0 0 0\nkey 6 0 1 0\nkey 6 0 0 0\ntext 63\n"
        "key Space 1 1 0\nfocus 0\nfocus 1\nkey c 0 1 0\n"
        "context board app 0\nkey c 0 1 0\ntext c\n"
        "context term app 0\nkey c 0 1 0\n"
        "key Space 1 1 0\nkey x 0 1 0\nkey y 0 1 0\nfocus 0\nkey y 0 1 0\n"
        "context term app 1\nkey Space 1 1 0\nkey Space 1 0 0\nkey c 0 1 0\n"
        "key Space 1 1 0\nkey Space 1 0 0\nkey s 0 1 0\n"
        "key Space 1 1 0\nkey ? 0 1 0\nkey j 0 1 0\nkey k 0 1 0\nkey q 0 1 0\ntext q\n"
        "context - overview 1\nkey j 0 1 0\nkey j 0 1 1\n"
        "quit\nkey a 0 1 0\nEOF", "r");
    assert(child);
    char output[1024];
    size_t n = fread(output, 1, sizeof output - 1, child);
    assert(feof(child) && pclose(child) == 0);
    output[n] = 0;
    assert(!strcmp(output,
                   "consume\nconsume\ninvoke desktop.help\nconsume\npass\npass\npass\n"
                   "consume\nconsume\ninvoke desktop.tab.new\nconsume\nconsume\n"
                   "consume\npass\npass\npass\n"
                   "consume\ninvoke board.clear\nconsume\n"
                   "consume\npass\n"
                   "consume\ninvoke desktop.stop\nconsume\npass\npass\n"
                   "consume\nconsume\nconsume\nconsume\n"
                   "consume\nconsume\ninvoke desktop.tree\n"
                   "consume\ninvoke desktop.help\nconsume\nconsume\nconsume\nconsume\n"
                   "consume\ninvoke overview.down\ninvoke overview.down\n"
                   "consume\n"));
}

static void malformed_routes(void)
{
    FILE *child = popen(
        "printf 'context board app 0\\nkey c 0 1 0\\000hidden\\nkey c 0 1 0 extra\\n"
        "%-4097s\\ncontext term app 0 extra\\nfocus 0 extra\\nquit extra\\n%-4096s' "
        "'key c 0 1 0' 'key c 0 1 0' | XDG_CONFIG_HOME= HOME= \"" COMMANDS_BIN "\" --route", "r");
    assert(child);
    char line[64];
    for (int i = 0; i < 7; i++)
        assert(fgets(line, sizeof line, child) && !strcmp(line, "consume\n"));
    assert(fgets(line, sizeof line, child) && !strcmp(line, "invoke board.clear\n"));
    assert(fgetc(child) == EOF && feof(child) && pclose(child) == 0);
}

int main(void)
{
    chords();
    inventory();
    config();
    conflicts();
    leader_conflicts();
    input();
    modes();
    stop_releases();
    stop_and_access();
    overlays();
    routing();
    malformed_routes();
    n2t_commands_free(registry);
    fclose(logfile);
    puts("command tests passed");
}
