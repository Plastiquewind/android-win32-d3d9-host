/* The counter rate behind QueryPerformanceCounter and RDTSC: CNTFRQ_EL0 is trusted only when the measurement
 * agrees with it, because some firmware leaves the register wrong. */
#include "../host/kernel32.c"
#include <assert.h>

void void_process_exit(uint32_t code, int detach) { (void)detach; _exit((int)code); }

int main(void)
{
    const uint64_t ms20 = 20000000u;
    /* The register agrees with the measurement (within 1%): kept as it is. */
    assert(void_counter_rate(19200000u, 384000u, ms20) == 19200000u);
    assert(void_counter_rate(19200000u, 386000u, ms20) == 19200000u);
    /* A wrong register (seen: 458190866 Hz for a 26 MHz counter): the measured rate, snapped to 26 MHz. */
    assert(void_counter_rate(458190866u, 520000u, ms20) == 26000000u);
    assert(void_counter_rate(458190866u, 520050u, ms20) == 26000000u);
    assert(void_counter_rate(0, 480000u, ms20) == 24000000u);
    /* A rate that is no common clock: the measurement itself. */
    assert(void_counter_rate(1000u, 600000u, ms20) == 30000000u);
    /* An unusable measurement leaves the register's value. */
    assert(void_counter_rate(24000000u, 0, ms20) == 24000000u);
    assert(void_counter_rate(24000000u, 480u, 10000u) == 24000000u);

    /* On this device: the calibrated rate matches the counter against CLOCK_MONOTONIC within 0.1%. */
    const uint64_t hz = void_counter_frequency();
    assert(hz && hz == void_counter_hz);
    const uint64_t ns0 = void_monotonic_ns(), t0 = counter_read();
    struct timespec wait = { 0, 200000000 };
    nanosleep(&wait, NULL);
    const uint64_t ns1 = void_monotonic_ns(), t1 = counter_read();
    const double measured = (double)(t1 - t0) * 1e9 / (double)(ns1 - ns0);
    assert(measured > (double)hz * 0.999 && measured < (double)hz * 1.001);

    /* QueryPerformanceCounter advances at its advertised 10 MHz. */
    const uint64_t q0 = qpc_now(), n0 = void_monotonic_ns();
    nanosleep(&wait, NULL);
    const uint64_t q1 = qpc_now(), n1 = void_monotonic_ns();
    const double qpc_hz = (double)(q1 - q0) * 1e9 / (double)(n1 - n0);
    assert(qpc_hz > 9990000.0 && qpc_hz < 10010000.0);
    printf("counter %llu Hz, QueryPerformanceCounter %.0f Hz\n", (unsigned long long)hz, qpc_hz);
    return 0;
}
