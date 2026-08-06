#include <stdio.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "esp_system.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_private/freertos_idf_additions_priv.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"
#include "bsp/esp-bsp.h"
#include "bsp/display.h"
#include "bsp_board_extra.h"
#include "audio_segment_recorder.h"
#include "runtime_config.h"
#include "wifi_manager.h"

#define TAG "audio_recorder"

#define N_SAMPLES 1024
#define SAMPLE_RATE 16000
#define CHANNELS 2
#define UI_STATUS_REFRESH_MS 200
#define UI_WIDTH 300
#define STATUS_MESSAGE_LEN 96
#define STARTUP_ERROR_MESSAGE_LEN 64
#define DISPLAY_AUTO_OFF_DELAY_MS 10000
#define RECORDING_WAKE_DOUBLE_TAP_WINDOW_MS 700
#define RECORDING_WAKE_MAX_TAP_MS 300
#define APP_COMMAND_QUEUE_LEN 4
#define APP_DEFERRED_NETWORK_START_DELAY_MS 750
#define APP_DEFERRED_NETWORK_START_STACK_SIZE 4096
#define APP_DEFERRED_NETWORK_START_PRIORITY 3
#define AUDIO_CAPTURE_TASK_PRIORITY 7
#define APP_HEAP_DIAGNOSTICS_ENABLED 1
#define APP_TASK_CENSUS_CAPACITY 24U

#if ESP_IDF_VERSION != ESP_IDF_VERSION_VAL(6, 0, 2)
#error "The B5 task census is coupled to ESP-IDF 6.0.2"
#endif

#if defined(CONFIG_FREERTOS_SMP) && CONFIG_FREERTOS_SMP
#error "The B5 task census requires the legacy non-SMP FreeRTOS implementation"
#endif

#if !defined(CONFIG_IDF_TARGET_ARCH_XTENSA) || !CONFIG_IDF_TARGET_ARCH_XTENSA
#error "The B5 task census requires the Xtensa FreeRTOS implementation"
#endif

#if !defined(CONFIG_FREERTOS_USE_TRACE_FACILITY) || !CONFIG_FREERTOS_USE_TRACE_FACILITY
#error "The B5 task census requires the FreeRTOS trace facility"
#endif

#if defined(CONFIG_FREERTOS_USE_TIMERS) || defined(CONFIG_FREERTOS_USE_STATS_FORMATTING_FUNCTIONS) || defined(CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS)
#error "The B5 task census requires timers and formatted/runtime statistics disabled"
#endif

_Static_assert(configNUM_CORES == 2,
               "The B5 task census requires the legacy two-core kernel lock");

typedef enum {
    APP_TASK_CENSUS_AUDIO_CAPTURE,
    APP_TASK_CENSUS_LVGL,
    APP_TASK_CENSUS_AUDIO_WRITER,
    APP_TASK_CENSUS_APP_CMD,
    APP_TASK_CENSUS_SWDRAW,
    APP_TASK_CENSUS_SEG_UPLOAD,
    APP_TASK_CENSUS_DEFER_NET,
    APP_TASK_CENSUS_WIFI_RETRY,
    APP_TASK_CENSUS_EXPECTATION_COUNT,
} app_task_census_index_t;

typedef struct {
    const char *name;
    UBaseType_t minimum_count;
    UBaseType_t maximum_count;
    UBaseType_t expected_priority;
} app_task_census_expectation_t;

typedef struct {
    TaskHandle_t handle;
    UBaseType_t task_number;
    UBaseType_t current_priority;
    UBaseType_t base_priority;
    eTaskState state;
    int8_t expectation_index;
    bool live;
} app_task_census_entry_t;

static const app_task_census_expectation_t app_task_census_expectations[APP_TASK_CENSUS_EXPECTATION_COUNT] = {
    [APP_TASK_CENSUS_AUDIO_CAPTURE] = {"audio_capture", 1, 1, 7},
    [APP_TASK_CENSUS_LVGL] = {"lvgl", 1, 1, 6},
    [APP_TASK_CENSUS_AUDIO_WRITER] = {"audio_writer", 1, 1, 5},
    [APP_TASK_CENSUS_APP_CMD] = {"app_cmd", 1, 1, 4},
    [APP_TASK_CENSUS_SWDRAW] = {"swdraw", 2, 2, 3},
    [APP_TASK_CENSUS_SEG_UPLOAD] = {"seg_upload", 1, 1, 3},
    [APP_TASK_CENSUS_DEFER_NET] = {"defer_net", 1, 1, 3},
    [APP_TASK_CENSUS_WIFI_RETRY] = {"wifi_retry", 0, 1, 3},
};

static TaskStatus_t app_task_census_status[APP_TASK_CENSUS_CAPACITY];
static app_task_census_entry_t app_task_census_entries[APP_TASK_CENSUS_CAPACITY];

_Static_assert(sizeof(app_task_census_status) == 864,
               "Reverify the ESP-IDF 6.0.2 TaskStatus_t census buffer");
_Static_assert(sizeof(app_task_census_expectations) == 128,
               "Reverify the ESP-IDF 6.0.2 census expectation table");
_Static_assert(sizeof(app_task_census_entries) == 576,
               "Reverify the bounded scalar census entries");

typedef enum {
    APP_UI_STATE_STARTING,
    APP_UI_STATE_STARTUP_ERROR,
    APP_UI_STATE_READY,
    APP_UI_STATE_RECORD_STARTING,
    APP_UI_STATE_RECORDING,
    APP_UI_STATE_RECORD_STOPPING,
    APP_UI_STATE_STOPPED,
    APP_UI_STATE_ERROR,
} app_ui_state_t;

typedef enum {
    APP_CMD_START_RECORDING,
    APP_CMD_STOP_RECORDING,
} app_command_type_t;

typedef struct {
    app_command_type_t type;
} app_command_t;

__attribute__((aligned(16))) int16_t raw_data[N_SAMPLES * CHANNELS];

static lv_obj_t *record_btn;
static lv_obj_t *stop_btn;
static lv_obj_t *status_label;
static lv_obj_t *wifi_label;
static lv_obj_t *segment_count_label;
static lv_obj_t *upload_error_label;
static lv_obj_t *wake_layer;
static lv_obj_t *startup_error_label;
static lv_timer_t *startup_error_timer;
static SemaphoreHandle_t app_state_mutex;
static QueueHandle_t app_command_queue;
static TaskHandle_t deferred_network_start_task_handle;
static app_ui_state_t app_ui_state = APP_UI_STATE_STARTING;
static TickType_t recording_started_tick;
static bool recorder_storage_error = false;
static bool force_display_on_pending;
static char startup_error_message[STARTUP_ERROR_MESSAGE_LEN] = "Storage/audio startup failed";
static bool startup_error_screen_event_registered = false;
static wl_handle_t storage_wl_handle = WL_INVALID_HANDLE;
static const TickType_t display_auto_off_delay_ticks = pdMS_TO_TICKS(DISPLAY_AUTO_OFF_DELAY_MS);
static const TickType_t recording_wake_double_tap_window_ticks = pdMS_TO_TICKS(RECORDING_WAKE_DOUBLE_TAP_WINDOW_MS);
static const TickType_t recording_wake_max_tap_ticks = pdMS_TO_TICKS(RECORDING_WAKE_MAX_TAP_MS);
static bool display_auto_off_enabled = true;
static bool display_auto_off_off = false;
static TickType_t last_touch_or_ui_activity_tick;
static TickType_t recording_wake_first_tap_tick;
static TickType_t recording_wake_press_start_tick;

static void refresh_recording_controls(void);
static void set_button_enabled(lv_obj_t *button, bool enabled);
static void set_status_text(const char *text);

static void app_heap_diag_log(const char *milestone)
{
#if APP_HEAP_DIAGNOSTICS_ENABLED
    const uint32_t internal_dma_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    size_t internal_dma_free = heap_caps_get_free_size(internal_dma_caps);
    size_t internal_dma_largest = heap_caps_get_largest_free_block(internal_dma_caps);
    size_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t internal_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t default_free = heap_caps_get_free_size(MALLOC_CAP_DEFAULT);
    size_t default_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT);
    size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);

    ESP_LOGI(TAG,
             "heap[%s]: internal_dma_free=%zu internal_dma_largest=%zu internal_free=%zu internal_largest=%zu default_free=%zu default_largest=%zu psram_free=%zu psram_largest=%zu",
             milestone,
             internal_dma_free,
             internal_dma_largest,
             internal_free,
             internal_largest,
             default_free,
             default_largest,
             psram_free,
             psram_largest);
#else
    (void)milestone;
#endif
}

static const char *app_task_census_state_name(eTaskState state)
{
    switch (state)
    {
    case eRunning:
        return "running";
    case eReady:
        return "ready";
    case eBlocked:
        return "blocked";
    case eSuspended:
        return "suspended";
    case eDeleted:
        return "deleted";
    case eInvalid:
    default:
        return "invalid";
    }
}

static int app_task_census_expectation_index(const char *task_name)
{
    if (task_name == NULL)
    {
        return -1;
    }

    for (int index = 0; index < APP_TASK_CENSUS_EXPECTATION_COUNT; index++)
    {
        if (strcmp(task_name, app_task_census_expectations[index].name) == 0)
        {
            return index;
        }
    }

    return -1;
}

static bool app_task_census_state_is_live(eTaskState state)
{
    return state == eRunning || state == eReady || state == eBlocked || state == eSuspended;
}

static void app_log_task_census(void)
{
    UBaseType_t observed_counts[APP_TASK_CENSUS_EXPECTATION_COUNT] = {0};
    bool priorities_match[APP_TASK_CENSUS_EXPECTATION_COUNT];
    TaskHandle_t first_swdraw_handle = NULL;
    UBaseType_t first_swdraw_task_number = 0;
    UBaseType_t capture_current_priority = 0;
    UBaseType_t capture_base_priority = 0;
    UBaseType_t maximum_other_current_priority = 0;
    UBaseType_t maximum_other_base_priority = 0;
    bool other_task_seen = false;
    bool swdraw_identities_distinct = true;

    for (int index = 0; index < APP_TASK_CENSUS_EXPECTATION_COUNT; index++)
    {
        priorities_match[index] = true;
    }

    int64_t census_start_us = esp_timer_get_time();
    prvTakeKernelLock();
    UBaseType_t task_count = uxTaskGetSystemState(app_task_census_status,
                                                  APP_TASK_CENSUS_CAPACITY,
                                                  NULL);
    UBaseType_t bounded_task_count = task_count;
    if (bounded_task_count > APP_TASK_CENSUS_CAPACITY)
    {
        bounded_task_count = APP_TASK_CENSUS_CAPACITY;
    }
    for (UBaseType_t task_index = 0; task_index < bounded_task_count; task_index++)
    {
        TaskStatus_t *status = &app_task_census_status[task_index];
        app_task_census_entry_t *entry = &app_task_census_entries[task_index];
        int expectation_index = app_task_census_expectation_index(status->pcTaskName);
        entry->handle = status->xHandle;
        entry->task_number = status->xTaskNumber;
        entry->current_priority = status->uxCurrentPriority;
        entry->base_priority = status->uxBasePriority;
        entry->state = status->eCurrentState;
        entry->expectation_index = (int8_t)expectation_index;
        entry->live = app_task_census_state_is_live(status->eCurrentState);
        status->pcTaskName = NULL;
    }
    prvReleaseKernelLock();
    int64_t census_duration_us = esp_timer_get_time() - census_start_us;
    bool snapshot_complete = task_count > 0 && task_count <= APP_TASK_CENSUS_CAPACITY;

    ESP_LOGI(TAG,
             "task_census_snapshot returned_count=%" PRIu32 " capacity=%u duration_us=%" PRIi64 " complete=%s",
             (uint32_t)task_count,
             APP_TASK_CENSUS_CAPACITY,
             census_duration_us,
             snapshot_complete ? "true" : "false");

    for (UBaseType_t task_index = 0; task_index < bounded_task_count; task_index++)
    {
        const app_task_census_entry_t *entry = &app_task_census_entries[task_index];
        int expectation_index = entry->expectation_index;
        if (expectation_index < 0)
        {
            continue;
        }

        const app_task_census_expectation_t *expectation =
            &app_task_census_expectations[expectation_index];
        const char *stable_name = expectation->name;

        if (!entry->live)
        {
            ESP_LOGI(TAG,
                     "task_census_entry name=%s handle=%p task_number=%" PRIu32 " state=%s current_priority=%" PRIu32 " base_priority=%" PRIu32 " live=false excluded=true",
                     stable_name,
                     (void *)entry->handle,
                     (uint32_t)entry->task_number,
                     app_task_census_state_name(entry->state),
                     (uint32_t)entry->current_priority,
                     (uint32_t)entry->base_priority);
            continue;
        }

        observed_counts[expectation_index]++;
        if (entry->current_priority != expectation->expected_priority ||
            entry->base_priority != expectation->expected_priority)
        {
            priorities_match[expectation_index] = false;
        }

        if (expectation_index == APP_TASK_CENSUS_AUDIO_CAPTURE)
        {
            capture_current_priority = entry->current_priority;
            capture_base_priority = entry->base_priority;
        }
        else
        {
            other_task_seen = true;
            if (entry->current_priority > maximum_other_current_priority)
            {
                maximum_other_current_priority = entry->current_priority;
            }
            if (entry->base_priority > maximum_other_base_priority)
            {
                maximum_other_base_priority = entry->base_priority;
            }
        }

        if (expectation_index == APP_TASK_CENSUS_SWDRAW)
        {
            if (observed_counts[expectation_index] == 1)
            {
                first_swdraw_handle = entry->handle;
                first_swdraw_task_number = entry->task_number;
            }
            else if (entry->handle == first_swdraw_handle ||
                     entry->task_number == first_swdraw_task_number)
            {
                swdraw_identities_distinct = false;
            }
        }

        ESP_LOGI(TAG,
                 "task_census_entry name=%s handle=%p task_number=%" PRIu32 " state=%s current_priority=%" PRIu32 " base_priority=%" PRIu32 " live=true excluded=false",
                 stable_name,
                 (void *)entry->handle,
                 (uint32_t)entry->task_number,
                 app_task_census_state_name(entry->state),
                 (uint32_t)entry->current_priority,
                 (uint32_t)entry->base_priority);
    }

    bool verdict_pass = snapshot_complete;
    for (int index = 0; index < APP_TASK_CENSUS_EXPECTATION_COUNT; index++)
    {
        const app_task_census_expectation_t *expectation = &app_task_census_expectations[index];
        bool count_matches = observed_counts[index] >= expectation->minimum_count &&
                             observed_counts[index] <= expectation->maximum_count;
        bool identity_matches = index != APP_TASK_CENSUS_SWDRAW || swdraw_identities_distinct;
        bool check_pass = count_matches && priorities_match[index] && identity_matches;
        verdict_pass = verdict_pass && check_pass;

        ESP_LOGI(TAG,
                 "task_census_check name=%s observed_count=%" PRIu32 " expected_min=%" PRIu32 " expected_max=%" PRIu32 " expected_priority=%" PRIu32 " result=%s",
                 expectation->name,
                 (uint32_t)observed_counts[index],
                 (uint32_t)expectation->minimum_count,
                 (uint32_t)expectation->maximum_count,
                 (uint32_t)expectation->expected_priority,
                 check_pass ? "PASS" : "FAIL");
    }

    bool capture_above_all = observed_counts[APP_TASK_CENSUS_AUDIO_CAPTURE] == 1 &&
                             other_task_seen &&
                             capture_current_priority > maximum_other_current_priority &&
                             capture_base_priority > maximum_other_base_priority;
    verdict_pass = verdict_pass && capture_above_all;

    ESP_LOGI(TAG,
             "task_census_verdict result=%s snapshot_complete=%s capture_above_all=%s swdraw_identities_distinct=%s wifi_retry_creation_site=wifi_manager.c:schedule_reconnect",
             verdict_pass ? "PASS" : "FAIL",
             snapshot_complete ? "true" : "false",
             capture_above_all ? "true" : "false",
             swdraw_identities_distinct ? "true" : "false");
}

static void app_state_lock(void)
{
    if (app_state_mutex)
    {
        xSemaphoreTake(app_state_mutex, portMAX_DELAY);
    }
}

static void app_state_unlock(void)
{
    if (app_state_mutex)
    {
        xSemaphoreGive(app_state_mutex);
    }
}

static void set_startup_error_message(const char *step, esp_err_t ret)
{
    ESP_LOGE(TAG, "%s failed: %s", step, esp_err_to_name(ret));
    snprintf(startup_error_message, sizeof(startup_error_message),
             "%s failed\n%s", step, esp_err_to_name(ret));
}

static app_ui_state_t app_state_get(void)
{
    app_state_lock();
    app_ui_state_t state = app_ui_state;
    app_state_unlock();
    return state;
}

static bool app_display_force_on_take(void)
{
    app_state_lock();
    bool force_on = force_display_on_pending;
    force_display_on_pending = false;
    app_state_unlock();
    return force_on;
}

static void app_state_snapshot(app_ui_state_t *state, TickType_t *started_tick, bool *storage_error)
{
    app_state_lock();
    if (state)
    {
        *state = app_ui_state;
    }
    if (started_tick)
    {
        *started_tick = recording_started_tick;
    }
    if (storage_error)
    {
        *storage_error = recorder_storage_error;
    }
    app_state_unlock();
}

static void app_state_set_ready(void)
{
    app_state_lock();
    app_ui_state = APP_UI_STATE_READY;
    recorder_storage_error = false;
    force_display_on_pending = false;
    app_state_unlock();
}

static void app_state_set_startup_error(void)
{
    app_state_lock();
    app_ui_state = APP_UI_STATE_STARTUP_ERROR;
    recorder_storage_error = false;
    app_state_unlock();
}

static bool app_command_send(app_command_type_t type)
{
    if (app_command_queue == NULL)
    {
        ESP_LOGE(TAG, "App command queue is not initialized");
        return false;
    }

    app_command_t command = {
        .type = type,
    };
    if (xQueueSend(app_command_queue, &command, 0) != pdPASS)
    {
        ESP_LOGE(TAG, "App command queue is full");
        return false;
    }

    return true;
}

static uint32_t ticks_to_seconds(TickType_t ticks)
{
    return (uint32_t)(pdTICKS_TO_MS(ticks) / 1000);
}

static bool recorder_start_facts_eligible(
    const audio_segment_recorder_ui_snapshot_t *recorder,
    wifi_manager_status_t wifi_status)
{
    if (recorder == NULL)
    {
        return false;
    }

    bool lifecycle_ready = !recorder->current_session_started ||
                           recorder->session_complete;
    return wifi_status == WIFI_MANAGER_STATUS_CONNECTED &&
           recorder->initialized &&
           !recorder->active &&
           recorder->namespace_state_known &&
           recorder->namespace_clear &&
           lifecycle_ready;
}

static bool app_start_eligible(
    app_ui_state_t state,
    const audio_segment_recorder_ui_snapshot_t *recorder,
    wifi_manager_status_t wifi_status)
{
    if (recorder == NULL)
    {
        return false;
    }

    bool lifecycle_ready =
        (state == APP_UI_STATE_READY && !recorder->current_session_started) ||
        (state == APP_UI_STATE_STOPPED && recorder->session_complete);
    return lifecycle_ready && recorder_start_facts_eligible(recorder, wifi_status);
}

static void app_command_start_recording(void)
{
    audio_segment_recorder_ui_snapshot_t recorder;
    audio_segment_recorder_get_ui_snapshot(&recorder);
    wifi_manager_status_t wifi_status = wifi_manager_get_status();

    app_state_lock();
    bool command_expected = app_ui_state == APP_UI_STATE_RECORD_STARTING;
    app_state_unlock();
    if (!command_expected || !recorder_start_facts_eligible(&recorder, wifi_status))
    {
        ESP_LOGW(TAG, "Recording start rejected after lifecycle/connectivity re-check");
        app_state_lock();
        if (app_ui_state == APP_UI_STATE_RECORD_STARTING)
        {
            app_ui_state = recorder.current_session_started
                               ? APP_UI_STATE_STOPPED
                               : APP_UI_STATE_READY;
        }
        app_state_unlock();
        return;
    }

    esp_err_t ret = audio_segment_recorder_start();
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Segment recording start failed: %s", esp_err_to_name(ret));
        app_state_lock();
        if (app_ui_state == APP_UI_STATE_RECORD_STARTING)
        {
            app_ui_state = APP_UI_STATE_ERROR;
            recorder_storage_error = true;
            force_display_on_pending = true;
        }
        app_state_unlock();
        return;
    }

    bool cloud_active = audio_segment_recorder_upload_enabled();
    ESP_LOGI(TAG, "Recording started%s",
             cloud_active ? " with segmented cloud upload" : " local-only segmented");

    bool stale_command = false;
    app_state_lock();
    if (app_ui_state == APP_UI_STATE_RECORD_STARTING)
    {
        app_ui_state = APP_UI_STATE_RECORDING;
        recording_started_tick = xTaskGetTickCount();
        recorder_storage_error = false;
    }
    else
    {
        stale_command = true;
    }
    app_state_unlock();

    if (stale_command)
    {
        (void)audio_segment_recorder_stop();
    }
    else
    {
        app_heap_diag_log("after recording starts");
    }
}

static void app_command_stop_recording(void)
{
    app_state_lock();
    bool command_expected = app_ui_state == APP_UI_STATE_RECORD_STOPPING;
    TickType_t started_tick = recording_started_tick;
    app_state_unlock();
    if (!command_expected)
    {
        ESP_LOGW(TAG, "Ignoring stale Stop command");
        return;
    }

    esp_err_t ret = audio_segment_recorder_stop();
    uint32_t saved_seconds = ticks_to_seconds(xTaskGetTickCount() - started_tick);

    app_state_lock();
    if (app_ui_state == APP_UI_STATE_RECORD_STOPPING)
    {
        app_ui_state = ret == ESP_OK ? APP_UI_STATE_STOPPED : APP_UI_STATE_ERROR;
        recorder_storage_error = ret != ESP_OK;
        force_display_on_pending = ret != ESP_OK;
    }
    app_state_unlock();

    if (ret == ESP_OK)
    {
        ESP_LOGI(TAG, "Recording stopped after %" PRIu32 " seconds", saved_seconds);
    }
    else
    {
        ESP_LOGE(TAG, "Recording finalize failed: %s", esp_err_to_name(ret));
    }
}

static void app_command_task(void *pvParameters)
{
    (void)pvParameters;

    app_command_t command;
    while (1)
    {
        if (xQueueReceive(app_command_queue, &command, portMAX_DELAY) != pdPASS)
        {
            continue;
        }

        switch (command.type)
        {
        case APP_CMD_START_RECORDING:
            app_command_start_recording();
            break;
        case APP_CMD_STOP_RECORDING:
            app_command_stop_recording();
            break;
        default:
            ESP_LOGW(TAG, "Unknown app command: %d", command.type);
            break;
        }
    }
}

static void display_auto_off_activity_mark(void)
{
    last_touch_or_ui_activity_tick = xTaskGetTickCount();
}

static void recording_wake_guard_reset(void)
{
    recording_wake_first_tap_tick = 0;
    recording_wake_press_start_tick = 0;
}

static void display_auto_off_overlay_update(void)
{
    if (wake_layer == NULL)
    {
        return;
    }

    if (display_auto_off_off)
    {
        lv_obj_clear_flag(wake_layer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(wake_layer);
    }
    else
    {
        lv_obj_add_flag(wake_layer, LV_OBJ_FLAG_HIDDEN);
    }
}

static void display_auto_off_wake(void)
{
    bool was_off = display_auto_off_off;

    if (display_auto_off_off)
    {
        esp_err_t ret = bsp_display_backlight_on();
        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to wake display: %s", esp_err_to_name(ret));
        }
        display_auto_off_off = false;
    }

    recording_wake_guard_reset();
    display_auto_off_activity_mark();
    display_auto_off_overlay_update();

    if (was_off)
    {
        refresh_recording_controls();
    }
}

static void display_auto_off_force_on(void)
{
    if (display_auto_off_off)
    {
        esp_err_t ret = bsp_display_backlight_on();
        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to restore display: %s", esp_err_to_name(ret));
        }
    }

    recording_wake_guard_reset();
    display_auto_off_off = false;
    display_auto_off_activity_mark();
    display_auto_off_overlay_update();
}

static void display_auto_off_maybe_sleep(void)
{
    if (!display_auto_off_enabled || display_auto_off_off)
    {
        return;
    }

    TickType_t now = xTaskGetTickCount();
    if (last_touch_or_ui_activity_tick == 0)
    {
        last_touch_or_ui_activity_tick = now;
    }

    if ((now - last_touch_or_ui_activity_tick) >= display_auto_off_delay_ticks)
    {
        esp_err_t ret = bsp_display_backlight_off();
        if (ret != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to turn display off: %s", esp_err_to_name(ret));
            display_auto_off_activity_mark();
            return;
        }

        ESP_LOGI(TAG, "Display backlight off after inactivity");
        display_auto_off_off = true;
        recording_wake_guard_reset();
        display_auto_off_overlay_update();
    }
}

static esp_err_t startup_storage_audio_init(void)
{
    ESP_LOGI(TAG, "Mounting wear-levelled FATFS");
    const esp_vfs_fat_mount_config_t fatfs_conf = {
        .max_files = CONFIG_STORAGE_MAX_FILES,
        .format_if_mount_failed = false,
        .allocation_unit_size = CONFIG_WL_SECTOR_SIZE,
        .use_one_fat = false,
    };

    esp_err_t ret = esp_vfs_fat_spiflash_mount_rw_wl(
        CONFIG_STORAGE_MOUNT_POINT,
        CONFIG_STORAGE_PARTITION_LABEL,
        &fatfs_conf,
        &storage_wl_handle);
    if (ret != ESP_OK)
    {
        set_startup_error_message("FATFS mount", ret);
        return ret;
    }

    uint64_t fatfs_total = 0;
    uint64_t fatfs_free = 0;
    ret = esp_vfs_fat_info(CONFIG_STORAGE_MOUNT_POINT, &fatfs_total, &fatfs_free);
    if (ret != ESP_OK)
    {
        set_startup_error_message("FATFS info", ret);
        return ret;
    }
    ESP_LOGI(TAG,
             "FATFS mounted: total=%" PRIu64 ", free=%" PRIu64,
             fatfs_total,
             fatfs_free);

    ESP_LOGI(TAG, "Initializing audio codec");
    ret = bsp_extra_codec_init();
    if (ret != ESP_OK)
    {
        set_startup_error_message("Audio codec init", ret);
        return ret;
    }

    return ESP_OK;
}

static void audio_capture_task(void *pvParameters)
{
    esp_err_t ret = ESP_OK;
    size_t bytes_read;

    while (1)
    {
        ret = bsp_extra_i2s_read(raw_data, N_SAMPLES * CHANNELS * sizeof(int16_t), &bytes_read, portMAX_DELAY);
        if (ret != ESP_OK || bytes_read != N_SAMPLES * CHANNELS * sizeof(int16_t))
        {
            ESP_LOGW(TAG, "I2S read error: %d, bytes: %d", ret, bytes_read);
            continue;
        }

        app_ui_state_t state = app_state_get();
        if (state != APP_UI_STATE_RECORDING &&
            state != APP_UI_STATE_RECORD_STOPPING)
        {
            continue;
        }

        esp_err_t segment_ret = audio_segment_recorder_write_pcm(raw_data, bytes_read);
        if (segment_ret != ESP_OK)
        {
            bool stop_failed_session = false;
            app_state_lock();
            if (app_ui_state == APP_UI_STATE_RECORDING)
            {
                app_ui_state = APP_UI_STATE_ERROR;
                recorder_storage_error = true;
                force_display_on_pending = true;
                stop_failed_session = true;
            }
            app_state_unlock();

            if (stop_failed_session)
            {
                audio_segment_recorder_stats_t stats;
                audio_segment_recorder_get_stats(&stats);
                ESP_LOGE(TAG,
                         "Segment recorder write failed: %s local_gap_count=%" PRIu32 " storage_overflow_count=%" PRIu32 " queue_overflow_count=%" PRIu32,
                         esp_err_to_name(segment_ret),
                         stats.local_gap_count,
                         stats.storage_overflow_count,
                         stats.queue_overflow_count);
                (void)audio_segment_recorder_stop();
            }
            continue;
        }
    }
}

static void set_label_text_if_changed(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL)
    {
        return;
    }

    const char *current = lv_label_get_text(label);
    if (current == NULL || strcmp(current, text) != 0)
    {
        lv_label_set_text(label, text);
    }
}

static void status_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    if (app_display_force_on_take())
    {
        display_auto_off_force_on();
    }

    app_ui_state_t state = APP_UI_STATE_READY;
    bool storage_error = false;
    app_state_snapshot(&state, NULL, &storage_error);

    audio_segment_recorder_ui_snapshot_t recorder;
    audio_segment_recorder_get_ui_snapshot(&recorder);
    wifi_manager_status_t wifi_status = wifi_manager_get_status();

    const char *wifi_text = "Wi-Fi: Connecting";
    if (wifi_status == WIFI_MANAGER_STATUS_CONNECTED)
    {
        wifi_text = "Wi-Fi: Connected";
    }
    else if (wifi_status == WIFI_MANAGER_STATUS_OFFLINE)
    {
        wifi_text = "Wi-Fi: Offline";
    }
    set_label_text_if_changed(wifi_label, wifi_text);

    char counts[48];
    snprintf(counts,
             sizeof(counts),
             "Uploaded %" PRIu32 " · Pending %" PRIu32,
             recorder.segments_uploaded,
             recorder.pending_segments);
    set_label_text_if_changed(segment_count_label, counts);
    set_label_text_if_changed(upload_error_label,
                              recorder.upload_error ? "Upload error" : "");

    char status[STATUS_MESSAGE_LEN];
    if (state == APP_UI_STATE_STARTING || state == APP_UI_STATE_RECORD_STARTING)
    {
        snprintf(status, sizeof(status), "Starting...");
    }
    else if (state == APP_UI_STATE_STARTUP_ERROR)
    {
        snprintf(status, sizeof(status), "Error");
    }
    else if (state == APP_UI_STATE_READY)
    {
        if (!recorder.namespace_state_known || !recorder.namespace_clear)
        {
            snprintf(status, sizeof(status), "Stopped · finalizing");
        }
        else if (wifi_status == WIFI_MANAGER_STATUS_CONNECTING)
        {
            snprintf(status, sizeof(status), "Connecting to Wi-Fi");
        }
        else if (wifi_status == WIFI_MANAGER_STATUS_OFFLINE)
        {
            snprintf(status, sizeof(status), "Offline");
        }
        else
        {
            snprintf(status, sizeof(status), "Ready");
        }
    }
    else if (state == APP_UI_STATE_RECORDING)
    {
        if (wifi_status != WIFI_MANAGER_STATUS_CONNECTED)
        {
            snprintf(status, sizeof(status), "Wi-Fi lost · recording locally");
        }
        else if (recorder.pending_segments > 0 && recorder.upload_target_segment_index > 0)
        {
            snprintf(status,
                     sizeof(status),
                     "Recording · uploading segment %" PRIu32,
                     recorder.upload_target_segment_index);
        }
        else
        {
            snprintf(status, sizeof(status), "Recording");
        }
    }
    else if (state == APP_UI_STATE_RECORD_STOPPING)
    {
        snprintf(status, sizeof(status), "Stopping...");
    }
    else if (state == APP_UI_STATE_STOPPED)
    {
        if (recorder.pending_segments > 0)
        {
            snprintf(status,
                     sizeof(status),
                     "Stopped · uploading %" PRIu32,
                     recorder.pending_segments);
        }
        else if (recorder.session_complete)
        {
            snprintf(status,
                     sizeof(status),
                     "Complete · %" PRIu32 " segments uploaded",
                     recorder.segments_uploaded);
        }
        else
        {
            snprintf(status, sizeof(status), "Stopped · finalizing");
        }
    }
    else
    {
        snprintf(status, sizeof(status), storage_error ? "Storage error" : "Error");
    }
    set_status_text(status);

    bool record_enabled = app_start_eligible(state, &recorder, wifi_status);
    bool stop_enabled = state == APP_UI_STATE_RECORDING && recorder.active;
    set_button_enabled(record_btn, record_enabled);
    set_button_enabled(stop_btn, stop_enabled);
    display_auto_off_maybe_sleep();
}

static void set_button_enabled(lv_obj_t *button, bool enabled)
{
    if (button == NULL)
    {
        return;
    }

    if (enabled)
    {
        lv_obj_remove_state(button, LV_STATE_DISABLED);
    }
    else
    {
        lv_obj_add_state(button, LV_STATE_DISABLED);
    }
}

static void refresh_recording_controls(void)
{
    app_ui_state_t state = APP_UI_STATE_READY;
    app_state_snapshot(&state, NULL, NULL);

    audio_segment_recorder_ui_snapshot_t recorder;
    audio_segment_recorder_get_ui_snapshot(&recorder);
    wifi_manager_status_t wifi_status = wifi_manager_get_status();

    bool record_enabled = app_start_eligible(state, &recorder, wifi_status);
    bool stop_enabled = state == APP_UI_STATE_RECORDING && recorder.active;

    set_button_enabled(record_btn, record_enabled);
    set_button_enabled(stop_btn, stop_enabled);
}

static void set_status_text(const char *text)
{
    set_label_text_if_changed(status_label, text);
}

static void record_button_event_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_CLICKED)
    {
        return;
    }

    display_auto_off_wake();

    app_ui_state_t previous_state = APP_UI_STATE_READY;
    app_state_snapshot(&previous_state, NULL, NULL);
    audio_segment_recorder_ui_snapshot_t recorder;
    audio_segment_recorder_get_ui_snapshot(&recorder);
    if (!app_start_eligible(previous_state, &recorder, wifi_manager_get_status()))
    {
        refresh_recording_controls();
        return;
    }

    bool accepted = false;
    app_state_lock();
    if (app_ui_state == previous_state)
    {
        app_ui_state = APP_UI_STATE_RECORD_STARTING;
        recorder_storage_error = false;
        accepted = true;
    }
    app_state_unlock();
    if (!accepted)
    {
        refresh_recording_controls();
        return;
    }

    display_auto_off_activity_mark();
    set_status_text("Starting...");
    refresh_recording_controls();

    if (!app_command_send(APP_CMD_START_RECORDING))
    {
        app_state_lock();
        if (app_ui_state == APP_UI_STATE_RECORD_STARTING)
        {
            app_ui_state = previous_state;
        }
        app_state_unlock();
        refresh_recording_controls();
    }
}

static void stop_button_event_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_CLICKED)
    {
        return;
    }

    display_auto_off_wake();

    app_state_lock();
    if (app_ui_state != APP_UI_STATE_RECORDING)
    {
        app_state_unlock();
        refresh_recording_controls();
        return;
    }
    app_ui_state = APP_UI_STATE_RECORD_STOPPING;
    app_state_unlock();

    display_auto_off_activity_mark();
    set_status_text("Stopping...");
    refresh_recording_controls();

    if (!app_command_send(APP_CMD_STOP_RECORDING))
    {
        app_state_lock();
        if (app_ui_state == APP_UI_STATE_RECORD_STOPPING)
        {
            app_ui_state = APP_UI_STATE_RECORDING;
        }
        app_state_unlock();
        refresh_recording_controls();
    }
}

static void wake_layer_event_cb(lv_event_t *event)
{
    lv_event_code_t code = lv_event_get_code(event);
    if (code != LV_EVENT_PRESSED &&
        code != LV_EVENT_RELEASED &&
        code != LV_EVENT_PRESS_LOST &&
        code != LV_EVENT_SHORT_CLICKED &&
        code != LV_EVENT_DOUBLE_CLICKED)
    {
        return;
    }

    if (!display_auto_off_off)
    {
        if (code == LV_EVENT_PRESSED)
        {
            display_auto_off_activity_mark();
        }
        recording_wake_guard_reset();
        return;
    }

    app_ui_state_t state = app_state_get();
    if (state != APP_UI_STATE_RECORDING)
    {
        recording_wake_guard_reset();
        if (code == LV_EVENT_PRESSED)
        {
            display_auto_off_wake();
        }
        return;
    }

    TickType_t now = xTaskGetTickCount();

    if (code == LV_EVENT_PRESS_LOST)
    {
        recording_wake_guard_reset();
        return;
    }

    if (code == LV_EVENT_PRESSED)
    {
        recording_wake_press_start_tick = now;
        return;
    }

    if (code == LV_EVENT_DOUBLE_CLICKED)
    {
        display_auto_off_wake();
        return;
    }

    if (code == LV_EVENT_RELEASED)
    {
        return;
    }

    if (code != LV_EVENT_SHORT_CLICKED)
    {
        return;
    }

    if (recording_wake_press_start_tick == 0)
    {
        recording_wake_guard_reset();
        return;
    }

    if (recording_wake_press_start_tick != 0)
    {
        TickType_t press_duration = now - recording_wake_press_start_tick;
        recording_wake_press_start_tick = 0;

        if (press_duration > recording_wake_max_tap_ticks)
        {
            recording_wake_guard_reset();
            return;
        }
    }

    if (recording_wake_first_tap_tick != 0 &&
        (now - recording_wake_first_tap_tick) <= recording_wake_double_tap_window_ticks)
    {
        display_auto_off_wake();
        return;
    }

    recording_wake_first_tap_tick = now;
}

static void ui_activity_event_cb(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_PRESSED)
    {
        display_auto_off_activity_mark();
    }
}

static void create_wake_layer(void)
{
    if (wake_layer != NULL)
    {
        return;
    }

    wake_layer = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(wake_layer);
    lv_obj_set_size(wake_layer, LV_PCT(100), LV_PCT(100));
    lv_obj_center(wake_layer);
    lv_obj_add_flag(wake_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(wake_layer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(wake_layer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(wake_layer, wake_layer_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(wake_layer, wake_layer_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(wake_layer, wake_layer_event_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_add_event_cb(wake_layer, wake_layer_event_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(wake_layer, wake_layer_event_cb, LV_EVENT_DOUBLE_CLICKED, NULL);
}

static void startup_error_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    display_auto_off_maybe_sleep();
}

static lv_obj_t *create_control_button(lv_obj_t *parent, const char *text, lv_event_cb_t event_cb)
{
    lv_obj_t *button = lv_button_create(parent);
    lv_obj_set_size(button, 82, 40);
    lv_obj_add_event_cb(button, event_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(button, ui_activity_event_cb, LV_EVENT_PRESSED, NULL);

    lv_obj_t *label = lv_label_create(button);
    lv_label_set_text(label, text);
    lv_obj_center(label);

    return button;
}

void create_app_ui(void)
{
    lv_obj_add_flag(lv_screen_active(), LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(lv_screen_active(), ui_activity_event_cb, LV_EVENT_PRESSED, NULL);

    lv_timer_create(status_timer_cb, UI_STATUS_REFRESH_MS, NULL);

    lv_obj_t *controls = lv_obj_create(lv_screen_active());
    lv_obj_set_size(controls, UI_WIDTH, 44);
    lv_obj_align(controls, LV_ALIGN_CENTER, 0, -25);
    lv_obj_set_flex_flow(controls, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(controls, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(controls, 0, 0);
    lv_obj_set_style_border_width(controls, 0, 0);
    lv_obj_set_style_bg_opa(controls, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(controls, LV_OBJ_FLAG_SCROLLABLE);

    record_btn = create_control_button(controls, "Start", record_button_event_cb);
    stop_btn = create_control_button(controls, "Stop", stop_button_event_cb);

    wifi_label = lv_label_create(lv_screen_active());
    lv_label_set_text(wifi_label, "Wi-Fi: Connecting");
    lv_obj_set_width(wifi_label, 420);
    lv_obj_set_style_text_align(wifi_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(wifi_label, LV_ALIGN_CENTER, 0, -90);

    status_label = lv_label_create(lv_screen_active());
    lv_label_set_text(status_label, "Starting...");
    lv_obj_set_width(status_label, 440);
    lv_obj_set_style_text_align(status_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(status_label, LV_ALIGN_CENTER, 0, 40);

    segment_count_label = lv_label_create(lv_screen_active());
    lv_label_set_text(segment_count_label, "Uploaded 0 · Pending 0");
    lv_obj_set_width(segment_count_label, 420);
    lv_obj_set_style_text_align(segment_count_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(segment_count_label, LV_ALIGN_CENTER, 0, 75);

    upload_error_label = lv_label_create(lv_screen_active());
    lv_label_set_text(upload_error_label, "");
    lv_obj_set_width(upload_error_label, 420);
    lv_obj_set_style_text_align(upload_error_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(upload_error_label, LV_ALIGN_CENTER, 0, 110);

    create_wake_layer();

    display_auto_off_activity_mark();
    display_auto_off_force_on();
    refresh_recording_controls();
}

void show_startup_error(void)
{
    lv_obj_add_flag(lv_screen_active(), LV_OBJ_FLAG_CLICKABLE);
    if (!startup_error_screen_event_registered)
    {
        lv_obj_add_event_cb(lv_screen_active(), ui_activity_event_cb, LV_EVENT_PRESSED, NULL);
        startup_error_screen_event_registered = true;
    }
    create_wake_layer();
    display_auto_off_activity_mark();
    display_auto_off_force_on();

    if (startup_error_label == NULL)
    {
        startup_error_label = lv_label_create(lv_screen_active());
        lv_obj_set_width(startup_error_label, 280);
        lv_label_set_long_mode(startup_error_label, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(startup_error_label, LV_TEXT_ALIGN_CENTER, 0);
    }
    lv_label_set_text(startup_error_label, startup_error_message);
    lv_obj_center(startup_error_label);
    lv_obj_move_foreground(startup_error_label);

    if (startup_error_timer == NULL)
    {
        startup_error_timer = lv_timer_create(startup_error_timer_cb, UI_STATUS_REFRESH_MS, NULL);
    }
}

static void deferred_network_start_task(void *pvParameters)
{
    (void)pvParameters;

    vTaskDelay(pdMS_TO_TICKS(APP_DEFERRED_NETWORK_START_DELAY_MS));
    ESP_LOGI(TAG, "Starting deferred Wi-Fi/upload services");

    esp_err_t wifi_ret = wifi_manager_start();
    app_heap_diag_log("after Wi-Fi start");
    if (wifi_ret != ESP_OK)
    {
        ESP_LOGW(TAG, "Wi-Fi startup failed, continuing offline: %s", esp_err_to_name(wifi_ret));
    }

    if (audio_segment_recorder_upload_enabled())
    {
        esp_err_t pending_upload_ret = audio_segment_recorder_start_pending_uploads();
        app_heap_diag_log("after pending segment upload start");
        if (pending_upload_ret != ESP_OK)
        {
            ESP_LOGW(TAG, "Pending segment upload startup failed: %s", esp_err_to_name(pending_upload_ret));
        }
    }

    app_log_task_census();

    deferred_network_start_task_handle = NULL;
    vTaskDelete(NULL);
}

void app_main(void)
{
    ESP_LOGI(TAG, "Starting audio recorder");
    runtime_config_log_startup_warnings();

    esp_err_t ret = ESP_OK;
    app_state_mutex = xSemaphoreCreateMutex();
    if (app_state_mutex == NULL)
    {
        ESP_LOGE(TAG, "Failed to create app state mutex");
        snprintf(startup_error_message, sizeof(startup_error_message),
                 "App state mutex failed\n%s", esp_err_to_name(ESP_ERR_NO_MEM));
        ret = ESP_ERR_NO_MEM;
    }

    app_heap_diag_log("before display init");
    lv_display_t *disp = bsp_display_start();
    app_heap_diag_log("after display init");

    bsp_display_lock(-1);
    if (ret == ESP_OK)
    {
        create_app_ui();
    }
    else
    {
        show_startup_error();
    }
    bsp_display_unlock();
    if (ret == ESP_OK)
    {
        app_heap_diag_log("after UI creation");
    }

    if (disp)
    {
        bsp_display_backlight_on();
    }

    if (ret == ESP_OK)
    {
        ret = startup_storage_audio_init();
        if (ret == ESP_OK)
        {
            app_heap_diag_log("after FATFS/audio init");
        }
    }
    if (ret == ESP_OK)
    {
        ret = audio_segment_recorder_init();
        if (ret != ESP_OK)
        {
            set_startup_error_message("Audio ring init", ret);
        }
        else
        {
            app_heap_diag_log("after audio ring/writer init");
        }
    }
    if (ret == ESP_OK)
    {
        app_command_queue = xQueueCreate(APP_COMMAND_QUEUE_LEN, sizeof(app_command_t));
        if (app_command_queue == NULL)
        {
            ESP_LOGE(TAG, "Failed to create app command queue");
            snprintf(startup_error_message, sizeof(startup_error_message),
                     "App command queue failed\n%s", esp_err_to_name(ESP_ERR_NO_MEM));
            ret = ESP_ERR_NO_MEM;
        }
    }
    if (ret == ESP_OK)
    {
        if (xTaskCreate(app_command_task, "app_cmd", 4 * 1024, NULL, 4, NULL) != pdPASS)
        {
            ESP_LOGE(TAG, "Failed to create app command task");
            snprintf(startup_error_message, sizeof(startup_error_message),
                     "App command task failed\n%s", esp_err_to_name(ESP_ERR_NO_MEM));
            ret = ESP_ERR_NO_MEM;
        }
    }

    if (ret == ESP_OK)
    {
        if (xTaskCreate(audio_capture_task,
                        "audio_capture",
                        6 * 1024,
                        NULL,
                        AUDIO_CAPTURE_TASK_PRIORITY,
                        NULL) != pdPASS)
        {
            ESP_LOGE(TAG, "Failed to create audio capture task");
            snprintf(startup_error_message, sizeof(startup_error_message),
                     "Audio task failed\n%s", esp_err_to_name(ESP_ERR_NO_MEM));
            ret = ESP_ERR_NO_MEM;
        }
    }

    if (ret == ESP_OK)
    {
        app_state_set_ready();
        bsp_display_lock(-1);
        set_status_text("Connecting to Wi-Fi");
        refresh_recording_controls();
        bsp_display_unlock();
    }
    else
    {
        app_state_set_startup_error();

        bsp_display_lock(-1);
        set_status_text("Error");
        show_startup_error();
        refresh_recording_controls();
        bsp_display_unlock();
        return;
    }

    if (xTaskCreate(deferred_network_start_task,
                    "defer_net",
                    APP_DEFERRED_NETWORK_START_STACK_SIZE,
                    NULL,
                    APP_DEFERRED_NETWORK_START_PRIORITY,
                    &deferred_network_start_task_handle) != pdPASS)
    {
        deferred_network_start_task_handle = NULL;
        ESP_LOGW(TAG, "Deferred Wi-Fi/cloud task could not start; continuing local-only");
    }
}
