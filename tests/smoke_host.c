#define _GNU_SOURCE
// Run a Lua smoke test with scoped child processes. Always reap on script error.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>

static pid_t children[16];

static int spawn(lua_State *L)
{
    char *args[64] = {0};
    int count = lua_gettop(L);
    luaL_argcheck(L, count > 0 && count < 64, 1, "invalid argv");
    for (int i = 0; i < count; ++i) args[i] = (char *)luaL_checkstring(L, i+1);
    size_t slot = 0;
    while (slot < 16 && children[slot]) ++slot;
    if (slot == 16) return luaL_error(L, "too many children");
    pid_t pid = fork();
    if (pid < 0) return luaL_error(L, "fork failed");
    if (!pid) {
        close_range(3, ~0U, 0);
        execvp(args[0], args);
        perror(args[0]);
        _exit(127);
    }
    children[slot] = pid;
    lua_pushinteger(L, slot);
    return 1;
}

static int stop(pid_t pid)
{
    int status;
    pid_t ret;
    do ret = waitpid(pid, &status, WNOHANG); while (ret < 0 && errno == EINTR);
    if (ret != 0) return -1;
    if (kill(pid, SIGTERM) < 0 && errno != ESRCH) return -1;
    for (int i = 0; i < 300; i++) {
        ret = waitpid(pid, &status, WNOHANG);
        if (ret == pid)
            return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ||
                   (WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM) ? 0 : -1;
        if (ret < 0 && errno != EINTR) return -1;
        usleep(10000);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return -1;
}

static int finish(lua_State *L)
{
    int slot = luaL_checkinteger(L, 1);
    luaL_argcheck(L, slot >= 0 && slot < 16 && children[slot], 1, "invalid child");
    pid_t pid = children[slot];
    children[slot] = 0;
    if (stop(pid)) return luaL_error(L, "child %d failed shutdown", (int)pid);
    return 0;
}

static int env(lua_State *L)
{
    if (setenv(luaL_checkstring(L, 1), luaL_checkstring(L, 2), 1))
        return luaL_error(L, "setenv failed");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    lua_State *L = luaL_newstate();
    if (!L) return 1;
    luaL_openlibs(L);
    lua_register(L, "spawn", spawn);
    lua_register(L, "finish", finish);
    lua_register(L, "setenv", env);
    lua_pushstring(L, argv[2]); lua_setglobal(L, "build");
    lua_pushstring(L, argv[3]); lua_setglobal(L, "tmp");
    lua_getglobal(L, "debug");
    lua_getfield(L, -1, "traceback");
    int failed = luaL_loadfile(L, argv[1]) || lua_pcall(L, 0, 0, 2);
    if (failed) fprintf(stderr, "%s\n", lua_tostring(L, -1));
    lua_close(L);
    for (int i = 15; i >= 0; i--)
        if (children[i] && stop(children[i])) failed = 1;
    return failed;
}
