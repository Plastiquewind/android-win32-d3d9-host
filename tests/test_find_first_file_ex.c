/* FindFirstFileExA/W: the extended arguments follow Windows' validation, and the ordinary find machinery
 * fills WIN32_FIND_DATA and hands the enumeration to FindNextFile/FindClose. stdcall stacks stay balanced.
 * Oracle: tests/find_first_file_ex_windows_oracle.py (info 0/1 and negative sentinels succeed, 2+ fail with 87;
 * search 2 fails with 50, 3+ with 87; flags 0..7 succeed, other bits fail with 87; success leaves last-error alone). */
#include "../host/files.c"
#include <assert.h>

static uint32_t api(const char *name, unsigned count, const uint32_t *args)
{
    const void_shim *shim = void_shim_find("kernel32.dll", name, 0);
    assert(shim);
    uint32_t before = g_esp;
    uint32_t result = void_call_guest(void_thunk(shim->fn, name), count, args, 1);
    assert(g_esp == before);
    return result;
}

static uint32_t guest_string(const char *s, int wide)
{
    uint32_t p = void_galloc((strlen(s) + 1) * 2);
    assert(p);
    uint32_t written = wide ? void_utf8_to_gw(s, p, (uint32_t)strlen(s) + 1)
                            : void_utf8_to_ga(s, p, (uint32_t)strlen(s) + 1);
    assert(written == strlen(s));
    return p;
}

static char *found_name(uint32_t data, int wide)
{
    return wide ? void_wstr_utf8(data + 44) : void_astr_utf8(data + 44);
}

int main(void)
{
    char root[] = "/data/local/tmp/port-findex-XXXXXX", data_dir[1024];
    char file[1024], child[1024];
    const char *root_dir = mkdtemp(root);
    assert(root_dir);
    snprintf(file, sizeof file, "%s/first.txt", root_dir);
    snprintf(child, sizeof child, "%s/subdir", root_dir);
    snprintf(data_dir, sizeof data_dir, "%s/userdata", root_dir);
    FILE *f = fopen(file, "wb");
    assert(f && !fclose(f));
    assert(!mkdir(child, 0700) && !mkdir(data_dir, 0700));

    assert(void_guest_reserve()); void_threads_init(); void_dispatch_init(); void_machine_enter();
    assert(void_files_init(root_dir, data_dir));
    uint32_t pattern[2] = { guest_string(PORT_GAME_ROOT "\\*", 0), guest_string(PORT_GAME_ROOT "\\*", 1) };
    uint32_t absent[2] = { guest_string(PORT_GAME_ROOT "\\absent*", 0), guest_string(PORT_GAME_ROOT "\\absent*", 1) };
    uint32_t missing[2] = { guest_string(PORT_GAME_ROOT "\\absent\\*", 0), guest_string(PORT_GAME_ROOT "\\absent\\*", 1) };
    uint32_t data = void_galloc(640);
    assert(data);
    uint32_t args[6];
    for (int wide = 0; wide < 2; ++wide) {
        const char *name = wide ? "FindFirstFileExW" : "FindFirstFileExA";

        /* Standard and basic info levels both fill the ordinary WIN32_FIND_DATA; last-error is untouched. */
        for (uint32_t info = 0; info <= 1; ++info) {
            memset(GPTR(data), 0xCD, 640);
            args[0] = pattern[wide]; args[1] = info; args[2] = data; args[3] = 0; args[4] = 0; args[5] = 0;
            void_set_last_error(0x1234);
            uint32_t handle = api(name, 6, args);
            assert(handle != WIN_INVALID_HANDLE && void_get_last_error() == 0x1234);
            assert((MEM32(data) & 0x10) && MEM32(data + 44 - 4) == 0);
            char *first = found_name(data, wide);
            assert(first && !strcmp(first, "."));
            free(first);
            assert(!MEM16(data + 44 + (wide ? 520 : 260)));    /* cAlternateFileName is empty */
            for (uint32_t byte = wide ? 592 : 320; byte < 640; ++byte) assert(MEM8(data + byte) == 0xCD);

            /* Enumerating covers both entries and the dot names, as it does for FindFirstFile. */
            uint32_t next[2] = { handle, data };
            int saw_file = 0, saw_child = 0;
            for (int i = 0; i < 8 && api(wide ? "FindNextFileW" : "FindNextFileA", 2, next); ++i) {
                char *entry = found_name(data, wide);
                assert(entry);
                if (!strcasecmp(entry, "first.txt")) saw_file = 1;
                if (!strcmp(entry, "subdir")) saw_child = 1;
                free(entry);
            }
            assert(saw_file && saw_child && void_get_last_error() == ERROR_NO_MORE_FILES_);
            assert(api("FindClose", 1, &handle));
        }

        /* Invalid levels and flags fail with the oracle's error and write nothing. */
        const uint32_t bad_info[] = { 2, 3, 4, 100, 0x7FFFFFFFu };
        const uint32_t bad_flags[] = { 8, 0x80000000u, 0xFFFFFFFFu };
        for (unsigned i = 0; i < sizeof bad_info / sizeof *bad_info; ++i) {
            memset(GPTR(data), 0xCD, 640);
            args[0] = pattern[wide]; args[1] = bad_info[i]; args[2] = data; args[3] = 0; args[4] = 0; args[5] = 0;
            void_set_last_error(0x1234);
            assert(api(name, 6, args) == WIN_INVALID_HANDLE && void_get_last_error() == ERROR_INVALID_PARAMETER_);
            for (uint32_t byte = 0; byte < 640; ++byte) assert(MEM8(data + byte) == 0xCD);
        }
        for (unsigned i = 0; i < sizeof bad_flags / sizeof *bad_flags; ++i) {
            args[0] = pattern[wide]; args[1] = 0; args[2] = data; args[3] = 0; args[4] = 0; args[5] = bad_flags[i];
            void_set_last_error(0x1234);
            assert(api(name, 6, args) == WIN_INVALID_HANDLE && void_get_last_error() == ERROR_INVALID_PARAMETER_);
        }
        const uint32_t bad_search[] = { 2, 3, 4, 0x7FFFFFFFu };
        for (unsigned i = 0; i < sizeof bad_search / sizeof *bad_search; ++i) {
            args[0] = pattern[wide]; args[1] = 0; args[2] = data; args[3] = bad_search[i]; args[4] = 0; args[5] = 0;
            void_set_last_error(0x1234);
            uint32_t expected_error = bad_search[i] == 2 ? ERROR_NOT_SUPPORTED_ : ERROR_INVALID_PARAMETER_;
            assert(api(name, 6, args) == WIN_INVALID_HANDLE && void_get_last_error() == expected_error);
        }

        /* Negative values read as int mean "default"; non-null filters are ignored for the supported
         * operations; the advisory directory search still lists dot names and files. */
        const uint32_t accepted[] = { 0xFFFFFFFEu, 0xFFFFFFFFu };
        for (unsigned i = 0; i < sizeof accepted / sizeof *accepted; ++i) {
            args[0] = pattern[wide]; args[1] = accepted[i]; args[2] = data; args[3] = accepted[i];
            args[4] = data; args[5] = accepted[i] & 7u;
            void_set_last_error(0x1234);
            uint32_t handle = api(name, 6, args);
            assert(handle != WIN_INVALID_HANDLE && void_get_last_error() == 0x1234);
            assert(api("FindClose", 1, &handle));
        }
        for (uint32_t flags = 1; flags <= 7; ++flags) {
            args[0] = pattern[wide]; args[1] = 0; args[2] = data; args[3] = 1; args[4] = data; args[5] = flags;
            void_set_last_error(0x1234);
            uint32_t handle = api(name, 6, args);
            assert(handle != WIN_INVALID_HANDLE && void_get_last_error() == 0x1234);
            assert(api("FindClose", 1, &handle));
        }

        args[0] = absent[wide]; args[1] = 0; args[2] = data; args[3] = 0; args[4] = 0; args[5] = 0;
        assert(api(name, 6, args) == WIN_INVALID_HANDLE && void_get_last_error() == ERROR_FILE_NOT_FOUND_);
        args[0] = missing[wide];
        assert(api(name, 6, args) == WIN_INVALID_HANDLE && void_get_last_error() == ERROR_PATH_NOT_FOUND_);
    }
    void_gfree(data);
    void_machine_leave();
    char cleanup[1200];
    snprintf(cleanup, sizeof cleanup, "rm -rf %s", root_dir);
    assert(!system(cleanup));
    puts("test_find_first_file_ex: ok");
    return 0;
}
