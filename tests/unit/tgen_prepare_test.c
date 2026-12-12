/* Exercise the real split driver with a fake MMIO transport. No hardware. */
#include <stdio.h>
#include <stdint.h>
#include "device/traffic_generator.h"

static int launches, acks, writes, config_writes, fail_config;
static uint64_t status;

int __wrap_avmm_mem_read64(struct avmm_mem *m, off_t off, uint64_t *v)
{
    (void)m;
    *v = off == TGEN_DEVICE_READY ? 1 :
         off == TGEN_LAST_TASK_DONE ? status :
         off == TGEN_DBG_COUNTERS ? (16ull << 32) | 16 : 0;
    return 0;
}

int __wrap_avmm_mem_write64(struct avmm_mem *m, off_t off, uint64_t v)
{
    (void)m; (void)v;
    writes++;
    if (off == TGEN_ADDRESS_REG) {
        config_writes++;
        if (fail_config) return -1;
    }
    if (off == TGEN_DATA_FRAME_VALID) {
        launches++;
        status = (123ull << 32) | TGEN_STATUS_SUCCESS;
    }
    if (off == TGEN_TASK_DONE_ACK) { acks++; status = 0; }
    return 0;
}

int main(void)
{
    tgen_handle_t h = {0};
    tgen_config_t c = {.address=0x180000000ull, .times=16, .stride=64};
    tgen_status_t st;
    uint32_t cycles, issued, responses;
    int bad = tgen_prepare(&h, &c) != 0;
    bad |= launches != 0 || acks != 0 || config_writes != 1;
    int before = writes;
    bad |= tgen_run_prepared_timed(&h, &st, &cycles) != 0;
    bad |= launches != 1 || acks != 1 || writes - before != 2;
    bad |= st != TGEN_STATUS_SUCCESS || cycles != 123;
    bad |= tgen_task_counts(&h, &issued, &responses) != 0;
    bad |= issued != 16 || responses != 16;
    bad |= tgen_run_timed(&h, &c, &st, &cycles) != 0;
    bad |= launches != 2 || acks != 2 || config_writes != 2;
    fail_config = 1;
    bad |= tgen_run_timed(&h, &c, &st, &cycles) == 0 || launches != 2;
    printf("tgen_prepare_test: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}
