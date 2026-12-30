#include <esp_timer.h>

#include "snt_port.h"

void snt_par_run(snt_par_fn f, int n, void* ctx) { f(0, n, ctx); }
int snt_scratch_id(void) { return 0; }
int64_t snt_now_us(void) { return esp_timer_get_time(); }
