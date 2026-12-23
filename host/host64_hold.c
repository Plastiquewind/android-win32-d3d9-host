/* The hold behind a menu the activity shows over the game (d3d9_hold.inc), for the 64-bit host: a guest thread waits in
 * its Present, without the host lock. The other guest threads run on; the ones that keep pace with frames stop too.
 * Include it after host64_sched.c. */
#include "host64.h"
void void_blocking_begin(void);                 /* host64_d3d9gl.c */
void void_blocking_end(void);
static int void_host_gate_owned(void) { return void_host64_locked() > 0; }
#include "d3d9_hold.inc"
