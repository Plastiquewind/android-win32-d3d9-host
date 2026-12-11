/* Folders above the two mapped roots ("C:", "C:\Users") exist, as on Windows: GetFileAttributesA reports a directory
 * and CreateDirectoryA fails with ERROR_ALREADY_EXISTS, so a game that creates a folder one level at a time from the
 * drive down reaches the levels the host maps. Built with the NDK clang for aarch64 on its own (include paths:
 * runtime/, host/, the lifter's recomp64_cpu runtime and the game layer) and run on a device; it uses
 * /data/local/tmp/host64_folders, or the folder given as its argument. */
#define RECOMP_TLS _Thread_local
#include "../host/host64.h"
#include "../host/host64_mem.c"
#include "../host/host64_dispatch.c"
#include "../host/host64_teb.c"
#include "../host/host64_heap.c"
#include "../host/host64_sched.c"
#include "../host/host64_files.c"
#include <stdio.h>

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

static CPU *cpu;
static uint64_t text;
static uint32_t attributes(const char *path) {
    strcpy((char *)void_guest64_mapped(text, 600), path);
    cpu->rcx = text;
    f_GetFileAttributesA(cpu);
    return (uint32_t)cpu->rax;
}
static int create_directory(const char *path) {
    strcpy((char *)void_guest64_mapped(text, 600), path);
    cpu->rcx = text; cpu->rdx = 0;
    f_CreateDirectoryA(cpu);
    return (int)cpu->rax;
}
static uint32_t last_error(void) { return rd_gs32(TEB64_LAST_ERROR); }

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "/data/local/tmp/host64_folders";
    char game[600], home[600], probe[700];
    snprintf(game, sizeof game, "%s/game", dir);
    snprintf(home, sizeof home, "%s/home", dir);
    host_mkdir(dir); host_mkdir(game); host_mkdir(home);
    void_files64_set_roots("C:\\Games\\Game", game, "C:\\Users\\player", home);

    if (void_guest64_reserve(1ull << 32)) { printf("cannot reserve guest memory\n"); return 1; }
    void_vm64_set_arena(0x10000000, 0xF0000000);
    void_thread64_t *t = void_thread64_create(0x100000, 5);
    CHECK(t);
    void_thread64_enter(t);
    cpu = t->cpu;
    text = void_vm64_alloc(0x1000, 0x10000, VOID64_PROT_READ | VOID64_PROT_WRITE);
    CHECK(text);

    const char *above[] = { "C:", "C:\\", "c:/", "C:\\Users", "C:\\Users\\", "c:/users", "C:\\Games", "\\Users" };
    for (size_t i = 0; i < sizeof above / sizeof *above; i++) {
        CHECK(attributes(above[i]) == 0x10u);
        CHECK(!create_directory(above[i]) && last_error() == ERR_ALREADY_EXISTS);
    }
    CHECK(attributes("C:\\Windows") == 0xFFFFFFFFu && last_error() == ERR_FILE_NOT_FOUND);  /* beside the roots */
    CHECK(attributes("C:\\Users\\other") == 0xFFFFFFFFu);
    CHECK(attributes("C:\\Users\\player") == 0x10u);                                        /* the roots themselves */
    CHECK(attributes("C:\\Games\\Game\\") == 0x10u);

    CHECK(attributes("C:\\Users\\player\\Saves") == 0xFFFFFFFFu);                            /* level by level */
    CHECK(create_directory("C:\\Users\\player\\Saves"));
    CHECK(attributes("C:\\Users\\player\\Saves") == 0x10u);
    CHECK(!create_directory("C:\\Users\\player\\Saves") && last_error() == ERR_ALREADY_EXISTS);
    snprintf(probe, sizeof probe, "%s/Saves", home);
    CHECK(is_dir(probe));
    rmdir(probe);

    printf(failures ? "%d failures\n" : "ok\n", failures);
    return failures != 0;
}
