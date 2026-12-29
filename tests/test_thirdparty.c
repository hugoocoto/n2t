#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <flag.h>
#define INCLUDE_CONF_IMPLEMENTATION
#include <conf.h>
#include <cum.h>
#define INCLUDE_FSTR_IMPLEMENTATION
#include <fstr.h>

#define CHECK(expr) do {                                                       \
        if (!(expr)) {                                                         \
                fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #expr); \
                exit(EXIT_FAILURE);                                            \
        }                                                                      \
} while (0)

static void
test_flags(void)
{
        char *args[] = { "./bin/demo", "-o", "out file", "input", "--count=42",
                         "-v", "extra", NULL };
        int argc = sizeof(args) / sizeof(args[0]) - 1;
        char **argv = args;
        const char *output, *count, *verbose, *quiet, *format;

        flag_program(.positionals = flag_list("INPUT"));
        flag_add(&output, "--output", "-o", .nargs = 1, .required = 1);
        flag_add(&count, "--count", .nargs = 1);
        flag_add(&verbose, "--verbose", "-v");
        flag_add(&quiet, "--quiet", "-q");
        flag_add(&format, "--format", .nargs = 1, .defaults = "text");

        CHECK(flag_parse(&argc, &argv) == 0);
        CHECK(output && strcmp(output, "out file") == 0);
        CHECK(count != NULL);
        char *end;
        CHECK(strtol(count, &end, 10) == 42 && *end == '\0');
        CHECK(verbose && !quiet);
        CHECK(format && strcmp(format, "text") == 0);
        CHECK(argc == 3);
        CHECK(strcmp(flag_basename(), "demo") == 0);
        CHECK(strcmp(argv[1], "input") == 0 && strcmp(argv[2], "extra") == 0);
        flag_free();
}

static void
test_config(void)
{
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !*tmp) tmp = "/tmp";
        char *path;
        CHECK(asprintf(&path, "%s/n2t-conf-XXXXXX", tmp) >= 0);
        int fd = mkstemp(path);
        CHECK(fd >= 0);
        const char lua[] = "return { app = { name = 'demo', count = 6 * 7, "
                           "enabled = true, ratio = 1.5, options = {true, false} } }";
        size_t offset = 0;
        while (offset < sizeof(lua) - 1) {
                ssize_t n = write(fd, lua + offset, sizeof(lua) - 1 - offset);
                if (n < 0 && errno == EINTR)
                        continue;
                if (n <= 0)
                        break;
                offset += (size_t)n;
        }

        int closed = close(fd);
        if (offset != sizeof(lua) - 1 || closed != 0) {
                CHECK(unlink(path) == 0);
                CHECK(offset == sizeof(lua) - 1);
                CHECK(closed == 0);
        }

        Conf conf;
        int status = Conf_open(&conf, path);
        CHECK(unlink(path) == 0);
        free(path);
        CHECK(status == CONF_OK);

        const char *name;
        int value;
        CHECK(Conf_get_str(conf, &name, "app.name") == CONF_OK);
        CHECK(strcmp(name, "demo") == 0);
        CHECK(Conf_get_int(conf, &value, "app.count") == CONF_OK && value == 42);
        CHECK(Conf_get_bool(conf, &value, "app.enabled") == CONF_OK && value == 1);
        CHECK(Conf_get_int(conf, &value, "app.ratio") == CONF_INVALID);
        CHECK(Conf_get_bool(conf, &value, "app.name") == CONF_INVALID);
        CHECK(Conf_get_str(conf, &name, "app.missing") == CONF_UNDEF);
        CHECK(Conf_get_len(conf, &value, "app.options") == CONF_OK && value == 2);
        CHECK(Conf_get_bool(conf, &value, "app.options.%d", 2) == CONF_OK && value == 0);
        CHECK(Conf_close(conf) == CONF_OK);
}

static void
test_arrays(void)
{
        Da(int) numbers = { 0 };
        Da_append(&numbers, 0);
        int initial = numbers.capacity;
        for (int i = 1; i < 129; ++i) {
                Da_append(&numbers, i);
                CHECK(numbers.count == i + 1 && numbers.capacity >= numbers.count);
        }
        CHECK(numbers.capacity > initial);
        Da_insert(&numbers, -1, 64);
        CHECK(numbers.count == 130 && numbers.items[64] == -1 && numbers.items[65] == 64);
        int index = 64;
        Da_remove(&numbers, index++);
        CHECK(index == 65 && numbers.count == 129);
        Da_remove_last(&numbers);
        CHECK(numbers.count == 128);

        int visited = 0;
        Da_foreach(item, numbers) {
                CHECK(Da_index(item, &numbers) == visited && *item == visited);
                ++visited;
        }
        CHECK(visited == 128);
        Da_foreach_reverse(item, numbers) {
                --visited;
                CHECK(*item == visited);
        }
        CHECK(visited == 0);
        Da_destroy(&numbers);
        CHECK(!numbers.items && numbers.count == 0 && numbers.capacity == 0);

        unsigned bits;
        Bf(bits);
        Bf_set(bits, 3u);
        CHECK(Bf_has(bits, 3u));
        Bf_clr(bits, 1u);
        CHECK(!Bf_has(bits, 1u) && Bf_has(bits, 2u));
        CHECK(MB(1) == KB(1024));
}

static int
compare_paths(const void *a, const void *b)
{
        return fstr_cmp(*(const Fast_Str *)a, *(const Fast_Str *)b);
}

static Fast_Str
lookup(const Fast_Str_Pool *sorted, const char *path)
{
        Fast_Str key = fstr_from_cstr(path);
        const Fast_Str *found = bsearch(&key, fstr_pool_data(sorted), fstr_pool_len(sorted),
                                        sizeof(key), compare_paths);
        fstr_free(key);
        return found ? *found : NULL;
}

static void
test_paths(void)
{
        Fast_Str_Pool *pool = fstr_pool_create();
        CHECK(fstr_pool_len(pool) == 0);
        Fast_Str second = fstr_pool_add_cstr(pool, "src/b/main.c");
        Fast_Str first = fstr_pool_add_cstr(pool, "src/a/main.c");
        fstr_pool_add_cstr(pool, "margin.c");
        fstr_pool_add_cstr(pool, "README");
        CHECK(fstr_pool_len(pool) == 4);
        CHECK(first != second && fstr_len(first) == strlen("src/a/main.c"));
        fstr_pool_sort(pool);
        CHECK(lookup(pool, "src/a/main.c") == first);
        CHECK(lookup(pool, "src/b/main.c") == second);
        CHECK(lookup(pool, "src/c/main.c") == NULL);
        CHECK(lookup(pool, "main.c") == NULL);

        // Zero errors still permits gaps between letters in the candidate.
        Fast_Str_Pattern *pattern = fstr_pattern_from_cstr("main.c");
        Fast_Str_Pool *matches = fstr_pool_filter_fuzzy(pattern, pool, 0);
        fstr_pool_free(pool);
        CHECK(fstr_pool_len(matches) == 3);
        fstr_pool_sort_fuzzy(pattern, matches);
        Fast_Str a = fstr_pool_get(matches, 0);
        Fast_Str b = fstr_pool_get(matches, 1);
        Fast_Str gap = fstr_pool_get(matches, 2);
        CHECK(strcmp(a, "src/a/main.c") == 0);
        CHECK(strcmp(b, "src/b/main.c") == 0);
        CHECK(strcmp(gap, "margin.c") == 0);
        Fast_Str_Match best = fstr_match(pattern, a);
        CHECK(best.start == 6 && best.end == fstr_len(a));
        CHECK(best.score == fstr_match(pattern, b).score);
        CHECK(best.score > fstr_match(pattern, gap).score);
        fstr_pool_free(matches);
        fstr_pattern_free(pattern);
}

int
main(void)
{
        test_flags();
        test_config();
        test_arrays();
        test_paths();
        puts("PASS: flag.h, conf.h, cum.h, fstr.h");
        return 0;
}
