#include <stdint.h>

int _fltused = 1;

__declspec(dllexport) int64_t pz_host_add_i64(int64_t a, int64_t b) {
    return a + b;
}

__declspec(dllexport) double pz_host_mix_f64(double a, double b) {
    return a * 1.5 + b;
}

__declspec(dllexport) uint64_t pz_host_reenter_guest(uint64_t depth, uint64_t val) {
    return depth + val;
}

__declspec(dllexport) uint64_t pz_host_tls_get(uint32_t slot) {
    (void)slot;
    return 0;
}

__declspec(dllexport) void pz_host_tls_set(uint32_t slot, uint64_t value) {
    (void)slot;
    (void)value;
}

__declspec(dllexport) void pz_host_record_step(uint32_t step) {
    (void)step;
}
