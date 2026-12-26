/* MoveFileExA/W against the answers recorded by move_file_ex_windows_oracle.py. */
#include "../host/files.c"
#include <assert.h>

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }

static char game[1024];

static uint32_t api(const char *name, unsigned count, const uint32_t *args)
{
    const void_shim *s = void_shim_find("kernel32.dll", name, 0); assert(s);
    uint32_t before = g_esp, result = void_call_guest(void_thunk(s->fn, name), count, args, 1);
    assert(before == g_esp); return result;
}

static uint32_t guest(const char *name, int wide)
{
    if (!name) return 0;
    char path[256]; snprintf(path, sizeof path, "%s\\%s", PORT_GAME_ROOT, name);
    uint32_t n = (uint32_t)strlen(path) + 1, p = void_galloc(n * 2); assert(p);
    if (wide) void_utf8_to_gw(path, p, n); else memcpy(GPTR(p), path, n);
    return p;
}

static void host_path(char *out, size_t size, const char *name) { snprintf(out, size, "%s/%s", game, name); }

static void put(const char *name, const char *text)
{
    char path[1200]; host_path(path, sizeof path, name);
    chmod(path, 0664);
    if (!strcmp(text, "<folder>")) { assert(!mkdir(path, 0775)); return; }
    FILE *f = fopen(path, "wb"); assert(f); fputs(text, f); assert(!fclose(f));
}

static void expect(const char *name, const char *text)
{
    char path[1200], got[64] = ""; host_path(path, sizeof path, name);
    struct stat st;
    if (!text) { assert(stat(path, &st)); return; }
    assert(!stat(path, &st));
    if (!strcmp(text, "<folder>")) { assert(S_ISDIR(st.st_mode)); return; }
    FILE *f = fopen(path, "rb"); assert(f); assert(fread(got, 1, sizeof got - 1, f)); fclose(f);
    assert(!strcmp(got, text));
}

static void clear(void)
{
    static const char *const names[] = { "a", "b", "c", "d", "e" };
    for (unsigned i = 0; i < 5; ++i) {
        char path[1200]; host_path(path, sizeof path, names[i]);
        if (unlink(path)) rmdir(path);
    }
}

static void move(int wide, const char *from, const char *to, uint32_t flags, uint32_t ok, uint32_t error)
{
    uint32_t args[3] = { guest(from, wide), guest(to, wide), flags };
    void_set_last_error(0);
    uint32_t got = api(wide ? "MoveFileExW" : "MoveFileExA", 3, args), last = void_get_last_error();
    if (got != ok || (!ok && last != error))
        fprintf(stderr, "FAIL %s -> %s flags %u: %u/%u, expected %u/%u\n", from ? from : "null", to ? to : "null", flags, got, last, ok, error);
    assert(got == ok && (ok || last == error));
}

int main(void)
{
    char root[] = "/data/local/tmp/port-move-file-XXXXXX", data[1024]; assert(mkdtemp(root));
    snprintf(game, sizeof game, "%s/game", root); snprintf(data, sizeof data, "%s/userdata", root);
    assert(!mkdir(game, 0775) && !mkdir(data, 0775));
    assert(!setenv("PORT_PART_GAME", game, 1));
    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    assert(void_files_init(game, data)); void_files_std_init();
    for (int wide = 0; wide < 2; ++wide) {
#define AB() do { clear(); put("a", "a"); put("b", "b"); } while (0)
#define UNCHANGED() do { expect("a", "a"); expect("b", "b"); } while (0)
        AB(); move(wide, "a", "b", 0, 0, 183); UNCHANGED();
        move(wide, "a", "b", 8, 0, 183); UNCHANGED();
        move(wide, "none", "b", 1, 0, 2); UNCHANGED();
        move(wide, "none\\x", "b", 1, 0, 3); UNCHANGED();
        move(wide, "a", "none\\x", 1, 0, 3); UNCHANGED();
        move(wide, "a", "a", 1, 1, 0); UNCHANGED();
        move(wide, "a", "a", 0, 1, 0); UNCHANGED();
        move(wide, NULL, "b", 1, 0, 3); UNCHANGED();
        move(wide, "a", NULL, 1, 0, 3); UNCHANGED();
        move(wide, "a", "b", 9, 1, 0); expect("a", NULL); expect("b", "a");
        AB(); move(wide, "a", "c", 1, 1, 0); expect("a", NULL); expect("b", "b"); expect("c", "a");
        AB(); move(wide, "a", "b", 3, 1, 0); expect("a", NULL); expect("b", "a");
        AB();
        char path[1200]; host_path(path, sizeof path, "b"); assert(!chmod(path, 0444));
        move(wide, "a", "b", 1, 0, 5); UNCHANGED();
        clear(); put("a", "a"); put("d", "<folder>");
        move(wide, "a", "d", 1, 0, 5); expect("a", "a"); expect("d", "<folder>");
        move(wide, "d", "a", 1, 1, 0); expect("d", NULL); expect("a", "<folder>");
        clear(); put("d", "<folder>"); put("e", "<folder>");
        move(wide, "d", "e", 1, 0, 5); expect("d", "<folder>"); expect("e", "<folder>");
        clear(); put("d", "<folder>");
        move(wide, "d", "e", 1, 1, 0); expect("d", NULL); expect("e", "<folder>");
        /* The guest sees the replaced file through its own calls, not a stale listing. */
        AB(); uint32_t name = guest("a", 1);
        assert(api("GetFileAttributesW", 1, &name) != 0xFFFFFFFFu);
        move(wide, "a", "b", 9, 1, 0);
        assert(api("GetFileAttributesW", 1, &name) == 0xFFFFFFFFu && void_get_last_error() == 2);
    }
    clear(); rmdir(game); printf("FIXTURE_ROOT=%s\n", root);
    puts("PASS MoveFileExA/W answer as the Windows oracle recorded");
    return 0;
}
