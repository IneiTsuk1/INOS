/* What Lua's own library cannot do, for scripts: local sys = require "sys".

       sys.sleep(SECONDS)       wait; it may be part of a second
       sys.now()                seconds since the start, exact: for measuring
       sys.pid()                this program's number
       sys.uname()              the system's name, its version and the machine */
#include <lauxlib.h>
#include <lua.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int sys_sleep(lua_State *L) {
    double seconds = luaL_checknumber(L, 1);
    luaL_argcheck(L, seconds >= 0 && seconds < 1e9, 1, "not a time to wait");
    struct timespec t = { .tv_sec = (time_t)seconds };
    t.tv_nsec = (long)((seconds - (double)t.tv_sec) * 1e9);
    nanosleep(&t, NULL);
    return 0;
}

static int sys_now(lua_State *L) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    lua_pushnumber(L, (double)t.tv_sec + (double)t.tv_nsec / 1e9);
    return 1;
}

static int sys_pid(lua_State *L) {
    lua_pushinteger(L, getpid());
    return 1;
}

static int sys_uname(lua_State *L) {
    struct utsname name;
    if (uname(&name) < 0) return luaL_error(L, "uname failed");
    lua_pushstring(L, name.sysname);
    lua_pushstring(L, name.release);
    lua_pushstring(L, name.machine);
    return 3;
}

int luaopen_sys(lua_State *L) {
    static const luaL_Reg functions[] = {
        { "sleep", sys_sleep }, { "now", sys_now }, { "pid", sys_pid }, { "uname", sys_uname }, { NULL, NULL }
    };
    luaL_newlib(L, functions);
    return 1;
}
