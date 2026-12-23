#include "sys_monitor.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "frost_errors.hpp"
#include "sdkconfig.h"

static const char* TAG = "FROST_SYS";

static constexpr int MAX_TASKS = 48;
static constexpr int64_t LEASE_US = 30LL * 1000 * 1000;

static std::atomic<int64_t> lease_until_us{0};
static std::atomic<uint32_t> period_ms{2000};
static std::atomic<bool> once_requested{false};
static TaskHandle_t monitor_task = nullptr;
static uint32_t seq = 0;

#if CONFIG_FREERTOS_USE_TRACE_FACILITY
static TaskStatus_t status_buf[MAX_TASKS];
#endif

struct PrevRun
{
    TaskHandle_t handle;
    uint32_t runtime;
};
static PrevRun prev_run[MAX_TASKS];
static int prev_count = 0;
static uint32_t prev_total = 0;
static bool prev_valid = false;

static void report_mem(const char* name, uint32_t caps)
{
    multi_heap_info_t info = {};
    heap_caps_get_info(&info, caps);
    const size_t total = heap_caps_get_total_size(caps);
    ESP_LOGI(TAG, "MEM name=%s free=%u total=%u min=%u big=%u",
             name,
             static_cast<unsigned>(info.total_free_bytes),
             static_cast<unsigned>(total),
             static_cast<unsigned>(info.minimum_free_bytes),
             static_cast<unsigned>(info.largest_free_block));
}

static uint32_t find_prev(TaskHandle_t h, bool* found)
{
    for (int i = 0; i < prev_count; ++i)
    {
        if (prev_run[i].handle == h)
        {
            *found = true;
            return prev_run[i].runtime;
        }
    }
    *found = false;
    return 0;
}

#if CONFIG_FREERTOS_USE_TRACE_FACILITY && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
/*
 * E23 (FR-ERR-06): a task has come within STACK_LOW_BYTES of its stack end.
 * The high-water mark never recovers, so each task is reported once per boot.
 */
static constexpr uint32_t STACK_LOW_BYTES = 256;
static constexpr int64_t STACK_REPORT_GAP_US = 60LL * 1000 * 1000;   // errors_raise() logs one E23 a minute

static void check_stacks(UBaseType_t n)
{
    static TaskHandle_t reported[8] = {};
    static int reported_count = 0;
    static int64_t last_report_us = 0;
    if (reported_count >= 8) return;
    const int64_t now = esp_timer_get_time();
    if (last_report_us != 0 && now - last_report_us < STACK_REPORT_GAP_US) return;
    for (UBaseType_t i = 0; i < n; ++i)
    {
        const TaskStatus_t& t = status_buf[i];
        const uint32_t free_bytes = static_cast<uint32_t>(t.usStackHighWaterMark) * sizeof(StackType_t);
        if (free_bytes >= STACK_LOW_BYTES) continue;
        bool known = false;
        for (int k = 0; k < reported_count; ++k) known = known || reported[k] == t.xHandle;
        if (known) continue;
        reported[reported_count++] = t.xHandle;
        last_report_us = now;
        char detail[48];
        std::snprintf(detail, sizeof(detail), "task %s: %u bytes left", t.pcTaskName ? t.pcTaskName : "?",
                      static_cast<unsigned>(free_bytes));
        errors_raise(err::STACK_LOW, detail);
        return;
    }
}
#endif

static void report_tasks(bool print)
{
#if CONFIG_FREERTOS_USE_TRACE_FACILITY && CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    configRUN_TIME_COUNTER_TYPE total_rt = 0;
    const UBaseType_t n = uxTaskGetSystemState(status_buf, MAX_TASKS, &total_rt);
    if (n == 0)
    {
        if (print) ESP_LOGW(TAG, "CPU core0=-1 core1=-1 tasks=%u window_ms=0", static_cast<unsigned>(uxTaskGetNumberOfTasks()));
        return;
    }
    /* 32-bit counters (esp_timer us) wrap every ~71 min: unsigned subtraction
     * still gives the right delta across one wrap. */
    const uint32_t total_now = static_cast<uint32_t>(total_rt);
    const uint32_t window = prev_valid ? (total_now - prev_total) : 0;

    if (print)
    {

    double core_busy[2] = {-1.0, -1.0};
    for (UBaseType_t i = 0; i < n; ++i)
    {
        const TaskStatus_t& t = status_buf[i];
        if (!t.pcTaskName || window == 0) continue;
        int idle_core = -1;
        if (std::strcmp(t.pcTaskName, "IDLE0") == 0) idle_core = 0;
        else if (std::strcmp(t.pcTaskName, "IDLE1") == 0) idle_core = 1;
        if (idle_core < 0) continue;
        bool found = false;
        const uint32_t before = find_prev(t.xHandle, &found);
        if (!found) continue;
        const double idle = (static_cast<double>(static_cast<uint32_t>(t.ulRunTimeCounter) - before) * 100.0) / window;
        double busy = 100.0 - idle;
        if (busy < 0) busy = 0;
        if (busy > 100) busy = 100;
        core_busy[idle_core] = busy;
    }

    ESP_LOGI(TAG, "CPU core0=%.1f core1=%.1f tasks=%u window_ms=%u",
             core_busy[0], core_busy[1], static_cast<unsigned>(n),
             static_cast<unsigned>(window / 1000));

    for (UBaseType_t i = 0; i < n; ++i)
    {
        const TaskStatus_t& t = status_buf[i];
        bool found = false;
        const uint32_t before = find_prev(t.xHandle, &found);
        double cpu = -1.0;
        if (found && window > 0)
        {
            cpu = (static_cast<double>(static_cast<uint32_t>(t.ulRunTimeCounter) - before) * 100.0) / window;
            if (cpu > 100) cpu = 100;
        }
        int core = -1;
#if CONFIG_FREERTOS_NUMBER_OF_CORES > 1 || !defined(CONFIG_FREERTOS_NUMBER_OF_CORES)
        const BaseType_t c = xTaskGetCoreID(t.xHandle);
        core = (c == tskNO_AFFINITY) ? -1 : static_cast<int>(c);
#endif
        static const char STATES[] = "XRBSDI";  /* running ready blocked suspended deleted invalid */
        const int si = static_cast<int>(t.eCurrentState);
        const char st = (si >= 0 && si < 6) ? STATES[si] : '?';
        ESP_LOGI(TAG, "TASK name=%s core=%d prio=%u state=%c stack_free=%u cpu=%.1f",
                 t.pcTaskName ? t.pcTaskName : "?",
                 core,
                 static_cast<unsigned>(t.uxCurrentPriority),
                 st,
                 static_cast<unsigned>(t.usStackHighWaterMark) * static_cast<unsigned>(sizeof(StackType_t)),
                 cpu);
    }
    }  /* print */

    check_stacks(n);

    prev_count = 0;
    for (UBaseType_t i = 0; i < n && prev_count < MAX_TASKS; ++i)
    {
        prev_run[prev_count++] = {status_buf[i].xHandle, static_cast<uint32_t>(status_buf[i].ulRunTimeCounter)};
    }
    prev_total = total_now;
    prev_valid = true;
#else
    if (print) ESP_LOGW(TAG, "CPU core0=-1 core1=-1 tasks=%u window_ms=0", static_cast<unsigned>(uxTaskGetNumberOfTasks()));
#endif
}

static void report_app()
{
    const esp_partition_t* p = esp_ota_get_running_partition();
    uint32_t flash = 0;
    esp_flash_get_size(nullptr, &flash);
    ESP_LOGI(TAG, "APP part=%s size=%u flash=%u",
             p ? p->label : "?",
             p ? static_cast<unsigned>(p->size) : 0u,
             static_cast<unsigned>(flash));
}

static void send_report()
{
    ++seq;
    ESP_LOGI(TAG, "BEGIN seq=%u up_ms=%llu period_ms=%u",
             static_cast<unsigned>(seq),
             static_cast<unsigned long long>(esp_timer_get_time() / 1000),
             static_cast<unsigned>(period_ms.load()));
    report_mem("internal", MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#if CONFIG_SPIRAM
    report_mem("psram", MALLOC_CAP_SPIRAM);
#endif
    report_mem("dma", MALLOC_CAP_DMA);
#ifdef MALLOC_CAP_EXEC   /* not defined while IRAM memory protection is on */
    report_mem("exec", MALLOC_CAP_EXEC);
#endif
    report_mem("rtc", MALLOC_CAP_RTCRAM);
    report_tasks(true);
    report_app();
    ESP_LOGI(TAG, "END seq=%u", static_cast<unsigned>(seq));
}

static void monitor_loop(void*)
{
    int64_t last_us = 0;
    for (;;)
    {
        const int64_t now = esp_timer_get_time();
        const bool leased = now < lease_until_us.load();
        if (once_requested.exchange(false) ||
            (leased && now - last_us >= static_cast<int64_t>(period_ms.load()) * 1000))
        {
            send_report();
            last_us = esp_timer_get_time();
        }
        else if (!leased && now - last_us >= 5LL * 1000 * 1000)
        {
            /* Keep a fresh baseline so the first leased report has CPU numbers. */
            report_tasks(false);
            last_us = now;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void sys_monitor_init()
{
    if (monitor_task) return;
    /* 4 KB: ESP_LOGI with floats. Priority 1 so it never delays the UI. */
    xTaskCreatePinnedToCore(monitor_loop, "frost_sysmon", 4096, nullptr, 1, &monitor_task, tskNO_AFFINITY);
}

bool sys_monitor_handle_line(const char* line)
{
    static const char PREFIX[] = "FROST SYS";
    if (std::strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0) return false;
    const char* arg = line + sizeof(PREFIX) - 1;
    while (*arg == ' ') ++arg;

    if (std::strncmp(arg, "ON", 2) == 0)
    {
        int s = std::atoi(arg + 2);
        if (s < 1) s = 2;
        if (s > 10) s = 10;
        const bool was_on = esp_timer_get_time() < lease_until_us.load();
        period_ms.store(static_cast<uint32_t>(s) * 1000);
        lease_until_us.store(esp_timer_get_time() + LEASE_US);
        if (!was_on)
        {
            ESP_LOGI(TAG, "ON period_s=%d", s);
            once_requested.store(true);
        }
    }
    else if (std::strcmp(arg, "OFF") == 0)
    {
        lease_until_us.store(0);
        ESP_LOGI(TAG, "OFF");
    }
    else if (std::strcmp(arg, "ONCE") == 0)
    {
        once_requested.store(true);
    }
    else
    {
        ESP_LOGW(TAG, "ERR usage: FROST SYS ON [1-10] | OFF | ONCE");
    }
    return true;
}
