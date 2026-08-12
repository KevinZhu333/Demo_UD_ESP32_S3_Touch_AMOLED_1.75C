#include "audio_segment_recorder.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"
#include "runtime_config.h"
#include "wifi_manager.h"

#define TAG "audio_segments"

#define SEGMENT_STORAGE_ROOT CONFIG_STORAGE_MOUNT_POINT
#define SEGMENT_PATH_LEN 160
#define SEGMENT_NAME_PREFIX "segment_"
#define SEGMENT_INDEX_DIGITS 6
#define SEGMENT_WAV_SUFFIX ".wav"
#define SEGMENT_META_SUFFIX ".meta.json"
#define SEGMENT_TMP_SUFFIX ".tmp"
#define SEGMENT_LONGEST_FILENAME_LEN \
    ((sizeof(SEGMENT_NAME_PREFIX) - 1) + SEGMENT_INDEX_DIGITS + \
     (sizeof(SEGMENT_META_SUFFIX) - 1) + (sizeof(SEGMENT_TMP_SUFFIX) - 1))
_Static_assert(SEGMENT_LONGEST_FILENAME_LEN <= CONFIG_FATFS_MAX_LFN,
               "Segment filenames exceed CONFIG_FATFS_MAX_LFN");
#define SEGMENT_UPLOAD_QUEUE_LEN 8
#define SEGMENT_UPLOAD_TASK_STACK_SIZE 8192
#define SEGMENT_UPLOAD_TASK_PRIORITY 3
#define SEGMENT_UPLOAD_STANDARD_RETRY_DELAY_MS 5000
#define SEGMENT_UPLOAD_CONNECTED_TIMEOUT_RETRY_DELAY_MS 1000
#define SEGMENT_UPLOAD_WIFI_WAIT_MS 15000
/* ESP-IDF applies this per connect/poll/read/write operation, not per POST. */
#define SEGMENT_UPLOAD_HTTP_TIMEOUT_MS 5000
#define SEGMENT_UPLOAD_IO_BUFFER_BYTES (16 * 1024)
#define SEGMENT_UPLOAD_SOCKET_WRITE_OVER_1S_US 1000000ULL
#define SEGMENT_ACK_MAX_BYTES 2048
#define SEGMENT_STORAGE_START_PROBE_BYTES 2048
_Static_assert(SEGMENT_ACK_MAX_BYTES <= SEGMENT_UPLOAD_IO_BUFFER_BYTES,
               "Segment ACK must fit the uploader scratch buffer");
#define PCM_RING_SLOT_BYTES 4096
#define PCM_RING_SLOT_COUNT 1024
#define PCM_RING_BYTES (PCM_RING_SLOT_BYTES * PCM_RING_SLOT_COUNT)
#define SEGMENT_WRITER_MAX_BATCH_SLOTS 8
#define SEGMENT_WRITER_MAX_BATCH_BYTES \
    (PCM_RING_SLOT_BYTES * SEGMENT_WRITER_MAX_BATCH_SLOTS)
_Static_assert(SEGMENT_WRITER_MAX_BATCH_BYTES == 32768,
               "Segment writer batch must remain 32 KiB");
#define SEGMENT_WRITER_TASK_STACK_SIZE 8192
#define SEGMENT_WRITER_TASK_PRIORITY 5
#define WAV_HEADER_SIZE 44
#define WAV_PCM_FORMAT 1
#define SAMPLE_RATE 16000
#define CHANNELS 2
#define BITS_PER_SAMPLE 16
#define BYTES_PER_SECOND (SAMPLE_RATE * CHANNELS * (BITS_PER_SAMPLE / 8))
#define SEGMENT_TARGET_PCM_BYTES \
    ((uint64_t)CONFIG_AUDIO_SEGMENT_SECONDS * (uint64_t)BYTES_PER_SECOND)
#define SEGMENT_MAX_NORMAL_PCM_BYTES \
    (((SEGMENT_TARGET_PCM_BYTES + (uint64_t)PCM_RING_SLOT_BYTES - 1ULL) / \
      (uint64_t)PCM_RING_SLOT_BYTES) * \
     (uint64_t)PCM_RING_SLOT_BYTES)
#define SEGMENT_UPLOAD_SNAPSHOT_BYTES \
    ((uint64_t)WAV_HEADER_SIZE + SEGMENT_MAX_NORMAL_PCM_BYTES)
_Static_assert(SEGMENT_TARGET_PCM_BYTES <= UINT32_MAX,
               "Configured segment target exceeds recorder byte counters");
_Static_assert(SEGMENT_MAX_NORMAL_PCM_BYTES <= UINT32_MAX - 36ULL,
               "Maximum normal PCM exceeds WAV uint32_t fields");
_Static_assert(SEGMENT_UPLOAD_SNAPSHOT_BYTES <= (uint64_t)SIZE_MAX,
               "Uploader snapshot exceeds size_t");
_Static_assert(SEGMENT_UPLOAD_SNAPSHOT_BYTES <= (uint64_t)INT_MAX,
               "Uploader snapshot exceeds HTTP content-length int");
#define SEGMENT_STORAGE_RESERVE_BYTES (64 * 1024)
_Static_assert(SEGMENT_UPLOAD_CONNECTED_TIMEOUT_RETRY_DELAY_MS <
                   SEGMENT_UPLOAD_STANDARD_RETRY_DELAY_MS,
               "Connected timeout retry must be faster than the standard retry");

typedef struct {
    FILE *fp;
    uint32_t data_bytes;
    uint32_t segment_index;
    uint64_t segment_start_ms;
    char path[SEGMENT_PATH_LEN];
} active_segment_t;

typedef struct {
    char path[SEGMENT_PATH_LEN];
    char run_id[96];
    uint32_t segment_index;
    uint64_t segment_start_ms;
    uint32_t data_bytes;
    uint32_t duration_ms;
    uint32_t local_gap_count;
    uint32_t storage_overflow_count;
    uint32_t upload_retry_count;
} upload_segment_t;

typedef struct {
    uint32_t segment_index;
    uint32_t slot_count;
    uint32_t ring_high_water_slots;
    uint64_t storage_can_accept_total_us;
    uint64_t storage_can_accept_max_us;
    uint64_t fwrite_total_us;
    uint64_t fwrite_max_us;
    uint64_t header_us;
    uint64_t flush_us;
    uint64_t fsync_us;
    uint64_t close_us;
    uint64_t metadata_us;
    uint64_t next_segment_open_us;
    bool emitted;
} writer_segment_timing_t;

typedef struct {
    bool filesystem_scan_performed;
    uint64_t filesystem_scan_us;
    uint64_t reservation_validation_us;
    uint64_t sha256_us;
    uint64_t http_open_header_us;
    uint64_t wav_fread_total_us;
    uint64_t socket_write_total_us;
    uint64_t response_ack_read_us;
    uint64_t ack_cleanup_total_us;
    uint32_t ack_cleanup_attempts;
    uint32_t uploader_task_min_free_stack_bytes;
    uint64_t total_attempt_us;
    uint32_t socket_write_call_count;
    uint64_t socket_write_completed_bytes;
    uint64_t socket_write_max_us;
    uint32_t socket_write_over_1s_count;
    uint32_t socket_write_failed_call_ordinal;
    int32_t socket_write_last_return;
    int32_t socket_write_errno;
} uploader_attempt_timing_t;

typedef struct {
    uint8_t *scratch;
    uint8_t *snapshot;
} uploader_task_context_t;

/* When both are needed, take storage_mutex before segment_mutex. */
static SemaphoreHandle_t segment_mutex;
/* Protects namespace operations and path reservations, never network I/O. */
static SemaphoreHandle_t storage_mutex;
static QueueHandle_t upload_queue;
static TaskHandle_t upload_task_handle;
static SemaphoreHandle_t writer_stop_semaphore;
static TaskHandle_t writer_task_handle;
static uint8_t *pcm_ring;
static uint32_t ring_head;
static uint32_t ring_tail;
static uint32_t ring_count;
static bool accepting;
static esp_err_t writer_result = ESP_OK;
static portMUX_TYPE runtime_init_spinlock = portMUX_INITIALIZER_UNLOCKED;
static bool runtime_objects_initializing;
static bool runtime_objects_ready;
static bool upload_task_starting;
static uploader_task_context_t uploader_task_context;
static active_segment_t active_segment;
static char active_storage_path[SEGMENT_PATH_LEN];
static char upload_storage_path[SEGMENT_PATH_LEN];
static bool recorder_active;
static bool upload_task_started;
static int64_t session_start_time_us = -1;
static audio_segment_recorder_stats_t recorder_stats;
static writer_segment_timing_t active_writer_timing;
/* UI-facing lifecycle facts are cached under segment_mutex; UI never scans FATFS. */
static bool ui_initialized;
static bool ui_current_session_started;
static bool ui_session_stopped;
static bool ui_namespace_state_known;
static bool ui_namespace_clear;
static bool ui_upload_error;
static uint32_t ui_upload_target_segment_index;
static uint32_t ui_upload_error_segment_index;
static char ui_upload_target_run_id[sizeof(recorder_stats.run_id)];
static char ui_upload_error_run_id[sizeof(recorder_stats.run_id)];

static void segment_writer_task(void *pvParameters);

static void put_le16(uint8_t *dest, uint16_t value)
{
    dest[0] = (uint8_t)(value & 0xff);
    dest[1] = (uint8_t)((value >> 8) & 0xff);
}

static void put_le32(uint8_t *dest, uint32_t value)
{
    dest[0] = (uint8_t)(value & 0xff);
    dest[1] = (uint8_t)((value >> 8) & 0xff);
    dest[2] = (uint8_t)((value >> 16) & 0xff);
    dest[3] = (uint8_t)((value >> 24) & 0xff);
}

static uint16_t get_le16(const uint8_t *src)
{
    return (uint16_t)src[0] | ((uint16_t)src[1] << 8);
}

static uint32_t get_le32(const uint8_t *src)
{
    return (uint32_t)src[0] |
           ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) |
           ((uint32_t)src[3] << 24);
}

static void build_wav_header(uint8_t header[WAV_HEADER_SIZE], uint32_t data_bytes)
{
    const uint32_t byte_rate = BYTES_PER_SECOND;
    const uint16_t block_align = CHANNELS * BITS_PER_SAMPLE / 8;

    memcpy(&header[0], "RIFF", 4);
    put_le32(&header[4], 36 + data_bytes);
    memcpy(&header[8], "WAVE", 4);
    memcpy(&header[12], "fmt ", 4);
    put_le32(&header[16], 16);
    put_le16(&header[20], WAV_PCM_FORMAT);
    put_le16(&header[22], CHANNELS);
    put_le32(&header[24], SAMPLE_RATE);
    put_le32(&header[28], byte_rate);
    put_le16(&header[32], block_align);
    put_le16(&header[34], BITS_PER_SAMPLE);
    memcpy(&header[36], "data", 4);
    put_le32(&header[40], data_bytes);
}

static esp_err_t write_wav_header(FILE *fp, uint32_t data_bytes)
{
    uint8_t header[WAV_HEADER_SIZE] = {0};
    build_wav_header(header, data_bytes);
    return fwrite(header, 1, sizeof(header), fp) == sizeof(header) ? ESP_OK : ESP_FAIL;
}

static void segment_lock(void)
{
    if (segment_mutex != NULL)
    {
        xSemaphoreTake(segment_mutex, portMAX_DELAY);
    }
}

static void segment_unlock(void)
{
    if (segment_mutex != NULL)
    {
        xSemaphoreGive(segment_mutex);
    }
}

static void storage_lock(void)
{
    if (storage_mutex != NULL)
    {
        xSemaphoreTake(storage_mutex, portMAX_DELAY);
    }
}

static void storage_unlock(void)
{
    if (storage_mutex != NULL)
    {
        xSemaphoreGive(storage_mutex);
    }
}

static bool runtime_objects_are_ready(void)
{
    taskENTER_CRITICAL(&runtime_init_spinlock);
    bool ready = runtime_objects_ready;
    taskEXIT_CRITICAL(&runtime_init_spinlock);
    return ready;
}

static esp_err_t ensure_runtime_objects(void)
{
    while (1)
    {
        bool initialize = false;
        taskENTER_CRITICAL(&runtime_init_spinlock);
        if (runtime_objects_ready)
        {
            taskEXIT_CRITICAL(&runtime_init_spinlock);
            return ESP_OK;
        }
        if (!runtime_objects_initializing)
        {
            runtime_objects_initializing = true;
            initialize = true;
        }
        taskEXIT_CRITICAL(&runtime_init_spinlock);

        if (!initialize)
        {
            vTaskDelay(1);
            continue;
        }

        SemaphoreHandle_t new_segment_mutex = xSemaphoreCreateMutex();
        SemaphoreHandle_t new_storage_mutex = xSemaphoreCreateMutex();
        SemaphoreHandle_t new_writer_stop_semaphore = xSemaphoreCreateBinary();
        QueueHandle_t new_upload_queue =
            xQueueCreate(SEGMENT_UPLOAD_QUEUE_LEN, sizeof(upload_segment_t));
        uint8_t *new_pcm_ring =
            heap_caps_malloc(PCM_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        esp_err_t ret = new_segment_mutex != NULL &&
                                new_storage_mutex != NULL &&
                                new_writer_stop_semaphore != NULL &&
                                new_pcm_ring != NULL &&
                                new_upload_queue != NULL
                            ? ESP_OK
                            : ESP_ERR_NO_MEM;

        if (ret == ESP_OK)
        {
            segment_mutex = new_segment_mutex;
            storage_mutex = new_storage_mutex;
            writer_stop_semaphore = new_writer_stop_semaphore;
            upload_queue = new_upload_queue;
            pcm_ring = new_pcm_ring;
            ring_head = 0;
            ring_tail = 0;
            ring_count = 0;
            accepting = false;
            writer_result = ESP_OK;

            if (xTaskCreate(segment_writer_task,
                            "audio_writer",
                            SEGMENT_WRITER_TASK_STACK_SIZE,
                            NULL,
                            SEGMENT_WRITER_TASK_PRIORITY,
                            &writer_task_handle) != pdPASS)
            {
                segment_mutex = NULL;
                storage_mutex = NULL;
                writer_stop_semaphore = NULL;
                upload_queue = NULL;
                pcm_ring = NULL;
                writer_task_handle = NULL;
                ret = ESP_ERR_NO_MEM;
            }
        }

        if (ret != ESP_OK)
        {
            if (new_segment_mutex != NULL)
            {
                vSemaphoreDelete(new_segment_mutex);
            }
            if (new_storage_mutex != NULL)
            {
                vSemaphoreDelete(new_storage_mutex);
            }
            if (new_writer_stop_semaphore != NULL)
            {
                vSemaphoreDelete(new_writer_stop_semaphore);
            }
            if (new_upload_queue != NULL)
            {
                vQueueDelete(new_upload_queue);
            }
            if (new_pcm_ring != NULL)
            {
                heap_caps_free(new_pcm_ring);
            }
        }

        taskENTER_CRITICAL(&runtime_init_spinlock);
        if (ret == ESP_OK)
        {
            runtime_objects_ready = true;
        }
        runtime_objects_initializing = false;
        taskEXIT_CRITICAL(&runtime_init_spinlock);
        return ret;
    }
}

static esp_err_t ensure_segment_storage(void)
{
    DIR *dir = opendir(SEGMENT_STORAGE_ROOT);
    if (dir == NULL)
    {
        ESP_LOGE(TAG, "Failed to open segment storage root: %s", SEGMENT_STORAGE_ROOT);
        return ESP_FAIL;
    }
    closedir(dir);

    return ESP_OK;
}

static esp_err_t storage_can_accept(size_t next_write_len, bool *can_accept)
{
    if (can_accept == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *can_accept = false;

    uint64_t total = 0;
    uint64_t free_now = 0;
    esp_err_t ret = esp_vfs_fat_info(SEGMENT_STORAGE_ROOT, &total, &free_now);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "FATFS info query failed: %s", esp_err_to_name(ret));
        return ret;
    }
    if (free_now > total)
    {
        ESP_LOGE(TAG,
                 "FATFS capacity query returned invalid values: total=%" PRIu64
                 " free=%" PRIu64,
                 total,
                 free_now);
        return ESP_FAIL;
    }

    *can_accept =
        free_now >= SEGMENT_STORAGE_RESERVE_BYTES &&
        (uint64_t)next_write_len <= free_now - SEGMENT_STORAGE_RESERVE_BYTES;
    return ESP_OK;
}

static void make_run_id(char *dest, size_t dest_len)
{
    int written = snprintf(dest,
                           dest_len,
                           "%s-%" PRId64,
                           runtime_config_device_id(),
                           (int64_t)esp_timer_get_time());
    if (written <= 0 || written >= (int)dest_len)
    {
        snprintf(dest, dest_len, "device-run");
    }
}

static uint64_t segment_start_ms_for_index(uint32_t segment_index)
{
    if (segment_index == 0)
    {
        return 0;
    }
    return (uint64_t)(segment_index - 1) * (uint64_t)CONFIG_AUDIO_SEGMENT_SECONDS * 1000ULL;
}

static uint32_t pending_segment_count_locked(void)
{
    return recorder_stats.segments_finalized > recorder_stats.segments_uploaded
               ? recorder_stats.segments_finalized - recorder_stats.segments_uploaded
               : 0;
}

static void latch_upload_error(const upload_segment_t *segment)
{
    if (segment == NULL || segment->run_id[0] == '\0' || segment->segment_index == 0)
    {
        return;
    }

    segment_lock();
    if (!ui_upload_error ||
        (ui_upload_error_segment_index == segment->segment_index &&
         strcmp(ui_upload_error_run_id, segment->run_id) == 0))
    {
        ui_upload_error = true;
        ui_upload_error_segment_index = segment->segment_index;
        snprintf(ui_upload_error_run_id,
                 sizeof(ui_upload_error_run_id),
                 "%s",
                 segment->run_id);
    }
    segment_unlock();
}

static void clear_matching_upload_error_locked(const upload_segment_t *segment)
{
    if (segment != NULL &&
        ui_upload_error &&
        ui_upload_error_segment_index == segment->segment_index &&
        strcmp(ui_upload_error_run_id, segment->run_id) == 0)
    {
        ui_upload_error = false;
        ui_upload_error_segment_index = 0;
        ui_upload_error_run_id[0] = '\0';
    }
}

static void publish_upload_target(const upload_segment_t *segment)
{
    if (segment == NULL || segment->run_id[0] == '\0' || segment->segment_index == 0)
    {
        return;
    }

    segment_lock();
    if (strcmp(recorder_stats.run_id, segment->run_id) == 0)
    {
        ui_upload_target_segment_index = segment->segment_index;
        snprintf(ui_upload_target_run_id,
                 sizeof(ui_upload_target_run_id),
                 "%s",
                 segment->run_id);
    }
    segment_unlock();
}

static void clear_matching_upload_target_locked(const upload_segment_t *segment)
{
    if (segment != NULL &&
        ui_upload_target_segment_index == segment->segment_index &&
        strcmp(ui_upload_target_run_id, segment->run_id) == 0)
    {
        ui_upload_target_segment_index = 0;
        ui_upload_target_run_id[0] = '\0';
    }
}

static uint64_t recorder_monotonic_ms(void)
{
    int64_t time_us = esp_timer_get_time();
    return time_us >= 0 ? (uint64_t)time_us / 1000ULL : 0;
}

static uint64_t recorder_elapsed_us(int64_t start_us)
{
    int64_t end_us = esp_timer_get_time();
    return start_us >= 0 && end_us >= start_us ? (uint64_t)(end_us - start_us) : 0;
}

static void sample_uploader_stack_min(uploader_attempt_timing_t *timing)
{
    if (timing == NULL)
    {
        return;
    }

    /* ESP-IDF reports this target's task stack high-water mark in bytes. */
    uint32_t min_free_bytes = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
    if (min_free_bytes < timing->uploader_task_min_free_stack_bytes)
    {
        timing->uploader_task_min_free_stack_bytes = min_free_bytes;
    }
}

static void timing_accumulate(uint64_t *total_us, uint64_t *max_us, uint64_t elapsed_us)
{
    *total_us += elapsed_us;
    if (elapsed_us > *max_us)
    {
        *max_us = elapsed_us;
    }
}

static void reset_writer_timing(uint32_t segment_index)
{
    memset(&active_writer_timing, 0, sizeof(active_writer_timing));
    active_writer_timing.segment_index = segment_index;
}

static void emit_writer_timing(writer_segment_timing_t *timing,
                               esp_err_t result,
                               bool next_open_attempted,
                               esp_err_t next_open_result)
{
    if (timing == NULL || timing->emitted || timing->slot_count == 0)
    {
        return;
    }
    timing->emitted = true;

    char run_id[sizeof(recorder_stats.run_id)];
    segment_lock();
    snprintf(run_id, sizeof(run_id), "%s", recorder_stats.run_id);
    segment_unlock();

    ESP_LOGI(TAG,
             "diagnostic_event=writer_segment_timing event_monotonic_ms=%" PRIu64 " run_id=%s segment_index=%" PRIu32 " slot_count=%" PRIu32 " ring_high_water_slots=%" PRIu32 " storage_can_accept_total_us=%" PRIu64 " storage_can_accept_max_us=%" PRIu64 " fwrite_total_us=%" PRIu64 " fwrite_max_us=%" PRIu64 " header_us=%" PRIu64 " flush_us=%" PRIu64 " fsync_us=%" PRIu64 " close_us=%" PRIu64 " metadata_us=%" PRIu64 " next_segment_open_us=%" PRIu64 " result=%s next_open_result=%s",
             recorder_monotonic_ms(),
             run_id,
             timing->segment_index,
             timing->slot_count,
             timing->ring_high_water_slots,
             timing->storage_can_accept_total_us,
             timing->storage_can_accept_max_us,
             timing->fwrite_total_us,
             timing->fwrite_max_us,
             timing->header_us,
             timing->flush_us,
             timing->fsync_us,
             timing->close_us,
             timing->metadata_us,
             timing->next_segment_open_us,
             esp_err_to_name(result),
             next_open_attempted ? esp_err_to_name(next_open_result) : "not_run");
}

static void emit_uploader_timing(const upload_segment_t *segment,
                                 const uploader_attempt_timing_t *timing,
                                 uint32_t retry_number,
                                 esp_err_t result)
{
    if (segment == NULL || timing == NULL)
    {
        return;
    }

    ESP_LOGI(TAG,
             "diagnostic_event=uploader_attempt_timing event_monotonic_ms=%" PRIu64 " run_id=%s segment_index=%" PRIu32 " retry_number=%" PRIu32 " filesystem_scan_performed=%s filesystem_scan_us=%" PRIu64 " reservation_validation_us=%" PRIu64 " sha256_us=%" PRIu64 " http_open_header_us=%" PRIu64 " wav_fread_total_us=%" PRIu64 " socket_write_total_us=%" PRIu64 " response_ack_read_us=%" PRIu64 " ack_cleanup_total_us=%" PRIu64 " ack_cleanup_attempts=%" PRIu32 " uploader_task_min_free_stack_bytes=%" PRIu32 " total_attempt_us=%" PRIu64 " result=%s socket_write_call_count=%" PRIu32 " socket_write_completed_bytes=%" PRIu64 " socket_write_max_us=%" PRIu64 " socket_write_over_1s_count=%" PRIu32 " socket_write_failed_call_ordinal=%" PRIu32 " socket_write_last_return=%" PRId32 " socket_write_errno=%" PRId32,
             recorder_monotonic_ms(),
             segment->run_id[0] != '\0' ? segment->run_id : "unknown",
             segment->segment_index,
             retry_number,
             timing->filesystem_scan_performed ? "true" : "false",
             timing->filesystem_scan_us,
             timing->reservation_validation_us,
             timing->sha256_us,
             timing->http_open_header_us,
             timing->wav_fread_total_us,
             timing->socket_write_total_us,
             timing->response_ack_read_us,
             timing->ack_cleanup_total_us,
             timing->ack_cleanup_attempts,
             timing->uploader_task_min_free_stack_bytes,
             timing->total_attempt_us,
             esp_err_to_name(result),
             timing->socket_write_call_count,
             timing->socket_write_completed_bytes,
             timing->socket_write_max_us,
             timing->socket_write_over_1s_count,
             timing->socket_write_failed_call_ordinal,
             timing->socket_write_last_return,
             timing->socket_write_errno);
}

static void segment_wav_path(char *dest, size_t dest_len, uint32_t segment_index)
{
    snprintf(dest,
             dest_len,
             SEGMENT_STORAGE_ROOT "/" SEGMENT_NAME_PREFIX "%06" PRIu32 SEGMENT_WAV_SUFFIX,
             segment_index);
}

static void segment_meta_path_for_index(char *dest, size_t dest_len, uint32_t segment_index)
{
    snprintf(dest,
             dest_len,
             SEGMENT_STORAGE_ROOT "/" SEGMENT_NAME_PREFIX "%06" PRIu32 SEGMENT_META_SUFFIX,
             segment_index);
}

static void segment_meta_path_for_upload(const upload_segment_t *segment, char *dest, size_t dest_len)
{
    segment_meta_path_for_index(dest, dest_len, segment->segment_index);
}

static void segment_tmp_meta_path_for_index(char *dest, size_t dest_len, uint32_t segment_index)
{
    char meta_path[SEGMENT_PATH_LEN];
    segment_meta_path_for_index(meta_path, sizeof(meta_path), segment_index);
    snprintf(dest, dest_len, "%s" SEGMENT_TMP_SUFFIX, meta_path);
}

static bool parse_segment_name(const char *name, const char *suffix, uint32_t *segment_index)
{
    if (name == NULL || suffix == NULL || segment_index == NULL)
    {
        return false;
    }

    const size_t prefix_len = sizeof(SEGMENT_NAME_PREFIX) - 1;
    if (strncmp(name, SEGMENT_NAME_PREFIX, prefix_len) != 0)
    {
        return false;
    }

    errno = 0;
    char *end = NULL;
    unsigned long parsed = strtoul(name + prefix_len, &end, 10);
    if (errno != 0 || end == name + prefix_len || parsed == 0 || parsed > UINT32_MAX || strcmp(end, suffix) != 0)
    {
        return false;
    }

    char expected[64];
    snprintf(expected, sizeof(expected), SEGMENT_NAME_PREFIX "%06" PRIu32 "%s", (uint32_t)parsed, suffix);
    if (strcmp(name, expected) != 0)
    {
        return false;
    }

    *segment_index = (uint32_t)parsed;
    return true;
}

static bool parse_segment_meta_name(const char *name, uint32_t *segment_index)
{
    return parse_segment_name(name, SEGMENT_META_SUFFIX, segment_index);
}

static bool parse_segment_tmp_meta_name(const char *name, uint32_t *segment_index)
{
    return parse_segment_name(name, SEGMENT_META_SUFFIX SEGMENT_TMP_SUFFIX, segment_index);
}

static bool parse_segment_wav_name(const char *name, uint32_t *segment_index)
{
    return parse_segment_name(name, SEGMENT_WAV_SUFFIX, segment_index);
}

static esp_err_t read_segment_metadata_path(const char *meta_path,
                                            uint32_t segment_index,
                                            upload_segment_t *segment);

static bool segment_identity_matches(const upload_segment_t *left, const upload_segment_t *right)
{
    return left != NULL && right != NULL &&
           left->segment_index == right->segment_index &&
           left->segment_start_ms == right->segment_start_ms &&
           left->data_bytes == right->data_bytes &&
           left->duration_ms == right->duration_ms &&
           strcmp(left->path, right->path) == 0 &&
           strcmp(left->run_id, right->run_id) == 0;
}

static esp_err_t validate_finalized_wav(const upload_segment_t *segment)
{
    const uint32_t block_align = CHANNELS * BITS_PER_SAMPLE / 8;
    if (segment == NULL ||
        segment->data_bytes == 0 ||
        segment->data_bytes > UINT32_MAX - WAV_HEADER_SIZE ||
        segment->data_bytes % block_align != 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint64_t expected_size = (uint64_t)WAV_HEADER_SIZE + segment->data_bytes;
    if ((uint64_t)segment->data_bytes > SEGMENT_MAX_NORMAL_PCM_BYTES ||
        expected_size > SEGMENT_UPLOAD_SNAPSHOT_BYTES)
    {
        ESP_LOGE(TAG,
                 "Preserving unsupported oversized finalized WAV run_id=%s segment_index=%" PRIu32 " data_bytes=%" PRIu32 " maximum_data_bytes=%" PRIu64,
                 segment->run_id[0] != '\0' ? segment->run_id : "unknown",
                 segment->segment_index,
                 segment->data_bytes,
                 SEGMENT_MAX_NORMAL_PCM_BYTES);
        return ESP_ERR_INVALID_SIZE;
    }

    struct stat st;
    if (stat(segment->path, &st) != 0 || st.st_size < 0)
    {
        return ESP_FAIL;
    }
    if ((uint64_t)st.st_size > SEGMENT_UPLOAD_SNAPSHOT_BYTES)
    {
        ESP_LOGE(TAG,
                 "Preserving unsupported oversized finalized WAV path=%s segment_index=%" PRIu32 " file_bytes=%" PRIu64 " maximum_file_bytes=%" PRIu64,
                 segment->path,
                 segment->segment_index,
                 (uint64_t)st.st_size,
                 SEGMENT_UPLOAD_SNAPSHOT_BYTES);
        return ESP_ERR_INVALID_SIZE;
    }
    if ((uint64_t)st.st_size != expected_size)
    {
        return ESP_FAIL;
    }

    FILE *fp = fopen(segment->path, "rb");
    if (fp == NULL)
    {
        return ESP_FAIL;
    }

    uint8_t header[WAV_HEADER_SIZE];
    size_t read_len = fread(header, 1, sizeof(header), fp);
    int close_ret = fclose(fp);
    if (read_len != sizeof(header) || close_ret != 0)
    {
        return ESP_FAIL;
    }

    uint32_t expected_duration_ms =
        (uint32_t)(((uint64_t)segment->data_bytes * 1000ULL) / BYTES_PER_SECOND);
    bool valid = memcmp(&header[0], "RIFF", 4) == 0 &&
                 get_le32(&header[4]) == 36U + segment->data_bytes &&
                 memcmp(&header[8], "WAVE", 4) == 0 &&
                 memcmp(&header[12], "fmt ", 4) == 0 &&
                 get_le32(&header[16]) == 16 &&
                 get_le16(&header[20]) == WAV_PCM_FORMAT &&
                 get_le16(&header[22]) == CHANNELS &&
                 get_le32(&header[24]) == SAMPLE_RATE &&
                 get_le32(&header[28]) == BYTES_PER_SECOND &&
                 get_le16(&header[32]) == CHANNELS * BITS_PER_SAMPLE / 8 &&
                 get_le16(&header[34]) == BITS_PER_SAMPLE &&
                 memcmp(&header[36], "data", 4) == 0 &&
                 get_le32(&header[40]) == segment->data_bytes &&
                 segment->duration_ms == expected_duration_ms;
    return valid ? ESP_OK : ESP_FAIL;
}

static esp_err_t write_segment_metadata_once(const upload_segment_t *segment)
{
    if (segment == NULL || segment->segment_index == 0 || segment->run_id[0] == '\0')
    {
        return ESP_ERR_INVALID_ARG;
    }

    char meta_path[SEGMENT_PATH_LEN];
    char tmp_path[SEGMENT_PATH_LEN];
    segment_meta_path_for_upload(segment, meta_path, sizeof(meta_path));
    segment_tmp_meta_path_for_index(tmp_path, sizeof(tmp_path), segment->segment_index);

    struct stat st;
    errno = 0;
    if (stat(meta_path, &st) == 0 || errno != ENOENT)
    {
        ESP_LOGE(TAG, "Refusing to replace segment metadata: %s", meta_path);
        return ESP_ERR_INVALID_STATE;
    }
    errno = 0;
    if (stat(tmp_path, &st) == 0 || errno != ENOENT)
    {
        ESP_LOGE(TAG, "Refusing to overwrite temporary segment metadata: %s", tmp_path);
        return ESP_ERR_INVALID_STATE;
    }

    cJSON *root = cJSON_CreateObject();
    if (root == NULL)
    {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = ESP_OK;
    if (cJSON_AddStringToObject(root, "type", "SEGMENT_UPLOAD_METADATA") == NULL ||
        cJSON_AddStringToObject(root, "run_id", segment->run_id) == NULL ||
        cJSON_AddNumberToObject(root, "segment_index", segment->segment_index) == NULL ||
        cJSON_AddNumberToObject(root, "segment_start_ms", (double)segment->segment_start_ms) == NULL ||
        cJSON_AddNumberToObject(root, "data_bytes", segment->data_bytes) == NULL ||
        cJSON_AddNumberToObject(root, "duration_ms", segment->duration_ms) == NULL ||
        cJSON_AddNumberToObject(root, "local_gap_count", segment->local_gap_count) == NULL ||
        cJSON_AddNumberToObject(root, "storage_overflow_count", segment->storage_overflow_count) == NULL ||
        cJSON_AddNumberToObject(root, "upload_retry_count", segment->upload_retry_count) == NULL)
    {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    char *json = cJSON_PrintUnformatted(root);
    if (json == NULL)
    {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    FILE *fp = fopen(tmp_path, "wb");
    if (fp == NULL)
    {
        free(json);
        ret = ESP_FAIL;
        goto cleanup;
    }
    size_t len = strlen(json);
    size_t written = fwrite(json, 1, len, fp);
    int flush_ret = fflush(fp);
    int sync_ret = flush_ret == 0 ? fsync(fileno(fp)) : -1;
    int close_ret = fclose(fp);
    free(json);
    if (written != len || flush_ret != 0 || sync_ret != 0 || close_ret != 0)
    {
        ret = ESP_FAIL;
        goto cleanup;
    }

    upload_segment_t persisted = {0};
    if (read_segment_metadata_path(tmp_path, segment->segment_index, &persisted) != ESP_OK ||
        !segment_identity_matches(segment, &persisted) ||
        validate_finalized_wav(&persisted) != ESP_OK)
    {
        ESP_LOGE(TAG, "Temporary segment metadata failed validation: %s", tmp_path);
        ret = ESP_FAIL;
        goto cleanup;
    }

    errno = 0;
    if (stat(meta_path, &st) == 0 || errno != ENOENT)
    {
        ESP_LOGE(TAG, "Canonical segment metadata appeared before promotion: %s", meta_path);
        ret = ESP_ERR_INVALID_STATE;
        goto cleanup;
    }
    if (rename(tmp_path, meta_path) != 0)
    {
        ret = ESP_FAIL;
    }

cleanup:
    cJSON_Delete(root);
    return ret;
}

static bool json_u32(cJSON *root, const char *key, uint32_t *value)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 || item->valuedouble > UINT32_MAX)
    {
        return false;
    }
    *value = (uint32_t)item->valuedouble;
    return true;
}

static bool json_u64(cJSON *root, const char *key, uint64_t *value)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0)
    {
        return false;
    }
    *value = (uint64_t)item->valuedouble;
    return true;
}

static esp_err_t read_segment_metadata_path(const char *meta_path,
                                            uint32_t segment_index,
                                            upload_segment_t *segment)
{
    if (meta_path == NULL || segment == NULL || segment_index == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    FILE *fp = fopen(meta_path, "rb");
    if (fp == NULL)
    {
        return ESP_FAIL;
    }
    if (fseek(fp, 0, SEEK_END) != 0)
    {
        fclose(fp);
        return ESP_FAIL;
    }
    long file_len = ftell(fp);
    if (file_len <= 0 || file_len > SEGMENT_ACK_MAX_BYTES || fseek(fp, 0, SEEK_SET) != 0)
    {
        fclose(fp);
        return ESP_FAIL;
    }

    char *json = calloc((size_t)file_len + 1, 1);
    if (json == NULL)
    {
        fclose(fp);
        return ESP_ERR_NO_MEM;
    }
    size_t read_len = fread(json, 1, (size_t)file_len, fp);
    fclose(fp);
    if (read_len != (size_t)file_len)
    {
        free(json);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (root == NULL)
    {
        return ESP_FAIL;
    }

    esp_err_t ret = ESP_OK;
    memset(segment, 0, sizeof(*segment));
    cJSON *run_id = cJSON_GetObjectItemCaseSensitive(root, "run_id");
    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type) ||
        strcmp(type->valuestring, "SEGMENT_UPLOAD_METADATA") != 0 ||
        !cJSON_IsString(run_id) ||
        run_id->valuestring == NULL ||
        run_id->valuestring[0] == '\0')
    {
        ret = ESP_FAIL;
        goto cleanup;
    }

    snprintf(segment->run_id, sizeof(segment->run_id), "%s", run_id->valuestring);
    segment_wav_path(segment->path, sizeof(segment->path), segment_index);
    if (!json_u32(root, "segment_index", &segment->segment_index) ||
        segment->segment_index != segment_index ||
        !json_u64(root, "segment_start_ms", &segment->segment_start_ms) ||
        !json_u32(root, "data_bytes", &segment->data_bytes) ||
        !json_u32(root, "duration_ms", &segment->duration_ms) ||
        !json_u32(root, "local_gap_count", &segment->local_gap_count) ||
        !json_u32(root, "storage_overflow_count", &segment->storage_overflow_count) ||
        !json_u32(root, "upload_retry_count", &segment->upload_retry_count))
    {
        ret = ESP_FAIL;
    }

cleanup:
    cJSON_Delete(root);
    return ret;
}

static esp_err_t path_presence(const char *path, bool *present)
{
    if (path == NULL || present == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    struct stat st;
    if (stat(path, &st) == 0)
    {
        *present = true;
        return ESP_OK;
    }
    if (errno == ENOENT)
    {
        *present = false;
        return ESP_OK;
    }
    return ESP_FAIL;
}

static esp_err_t remove_path_if_present(const char *path)
{
    if (remove(path) == 0 || errno == ENOENT)
    {
        return ESP_OK;
    }
    return ESP_FAIL;
}

static esp_err_t load_pending_segment(uint32_t segment_index, upload_segment_t *segment)
{
    if (segment == NULL || segment_index == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    char wav_path[SEGMENT_PATH_LEN];
    char meta_path[SEGMENT_PATH_LEN];
    char tmp_path[SEGMENT_PATH_LEN];
    segment_wav_path(wav_path, sizeof(wav_path), segment_index);
    segment_meta_path_for_index(meta_path, sizeof(meta_path), segment_index);
    segment_tmp_meta_path_for_index(tmp_path, sizeof(tmp_path), segment_index);

    bool wav_exists = false;
    bool meta_exists = false;
    bool tmp_exists = false;
    if (path_presence(wav_path, &wav_exists) != ESP_OK ||
        path_presence(meta_path, &meta_exists) != ESP_OK ||
        path_presence(tmp_path, &tmp_exists) != ESP_OK)
    {
        ESP_LOGE(TAG,
                 "Unable to inspect pending segment artifacts segment_index=%" PRIu32,
                 segment_index);
        return ESP_FAIL;
    }

    if (!wav_exists)
    {
        if (meta_exists || tmp_exists)
        {
            ESP_LOGE(TAG,
                     "Preserving metadata without WAV as ambiguous segment_index=%" PRIu32,
                     segment_index);
            return ESP_FAIL;
        }
        return ESP_ERR_NOT_FOUND;
    }

    if (meta_exists && tmp_exists)
    {
        ESP_LOGE(TAG,
                 "Preserving canonical and temporary metadata as ambiguous segment_index=%" PRIu32,
                 segment_index);
        return ESP_FAIL;
    }

    if (meta_exists)
    {
        upload_segment_t canonical = {0};
        if (read_segment_metadata_path(meta_path, segment_index, &canonical) != ESP_OK ||
            validate_finalized_wav(&canonical) != ESP_OK)
        {
            ESP_LOGE(TAG,
                     "Preserving invalid or ambiguous canonical metadata segment_index=%" PRIu32,
                     segment_index);
            return ESP_FAIL;
        }

        *segment = canonical;
        return ESP_OK;
    }

    if (tmp_exists)
    {
        upload_segment_t recovered = {0};
        if (read_segment_metadata_path(tmp_path, segment_index, &recovered) != ESP_OK ||
            validate_finalized_wav(&recovered) != ESP_OK)
        {
            ESP_LOGE(TAG,
                     "Preserving invalid or ambiguous temporary metadata segment_index=%" PRIu32,
                     segment_index);
            return ESP_FAIL;
        }

        if (rename(tmp_path, meta_path) != 0)
        {
            ESP_LOGW(TAG, "Failed to promote recovered segment metadata: %s", tmp_path);
            return ESP_FAIL;
        }
        ESP_LOGI(TAG,
                 "Recovered interrupted segment metadata commit segment_index=%" PRIu32,
                 segment_index);
        *segment = recovered;
        return ESP_OK;
    }

    ESP_LOGE(TAG,
             "Preserving nonempty or size-ambiguous WAV without recoverable metadata path=%s segment_index=%" PRIu32,
             wav_path,
             segment_index);
    return ESP_FAIL;
}

/* Called during recorder initialization, before recording or uploading can start. */
static esp_err_t cleanup_interrupted_empty_active_wavs(void)
{
    storage_lock();
    segment_lock();
    bool lifecycle_idle = !recorder_active &&
                          !accepting &&
                          active_segment.fp == NULL;
    segment_unlock();
    if (!lifecycle_idle ||
        active_storage_path[0] != '\0' ||
        upload_storage_path[0] != '\0')
    {
        storage_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    while (1)
    {
        DIR *dir = opendir(SEGMENT_STORAGE_ROOT);
        if (dir == NULL)
        {
            storage_unlock();
            return ESP_FAIL;
        }

        bool found = false;
        uint32_t found_index = 0;
        char found_path[SEGMENT_PATH_LEN] = {0};
        int scan_errno = 0;
        while (1)
        {
            errno = 0;
            struct dirent *entry = readdir(dir);
            if (entry == NULL)
            {
                scan_errno = errno;
                break;
            }

            uint32_t segment_index = 0;
            if (!parse_segment_wav_name(entry->d_name, &segment_index))
            {
                continue;
            }

            char wav_path[SEGMENT_PATH_LEN];
            char meta_path[SEGMENT_PATH_LEN];
            char tmp_path[SEGMENT_PATH_LEN];
            segment_wav_path(wav_path, sizeof(wav_path), segment_index);
            segment_meta_path_for_index(meta_path, sizeof(meta_path), segment_index);
            segment_tmp_meta_path_for_index(tmp_path, sizeof(tmp_path), segment_index);

            bool meta_exists = false;
            bool tmp_exists = false;
            if (path_presence(meta_path, &meta_exists) != ESP_OK ||
                path_presence(tmp_path, &tmp_exists) != ESP_OK)
            {
                ESP_LOGE(TAG,
                         "Preserving size-ambiguous interrupted WAV after sidecar inspection failure path=%s segment_index=%" PRIu32,
                         wav_path,
                         segment_index);
                continue;
            }
            if (meta_exists || tmp_exists)
            {
                continue;
            }

            struct stat wav_stat;
            if (stat(wav_path, &wav_stat) != 0)
            {
                ESP_LOGE(TAG,
                         "Preserving size-ambiguous interrupted WAV after stat failure path=%s segment_index=%" PRIu32,
                         wav_path,
                         segment_index);
                continue;
            }
            if (!S_ISREG(wav_stat.st_mode))
            {
                ESP_LOGE(TAG,
                         "Preserving non-regular exact-name interrupted artifact path=%s segment_index=%" PRIu32,
                         wav_path,
                         segment_index);
                continue;
            }
            if (wav_stat.st_size != 0)
            {
                continue;
            }

            found = true;
            found_index = segment_index;
            snprintf(found_path, sizeof(found_path), "%s", wav_path);
            break;
        }

        closedir(dir);
        if (scan_errno != 0)
        {
            storage_unlock();
            return ESP_FAIL;
        }
        if (!found)
        {
            storage_unlock();
            return ESP_OK;
        }

        char meta_path[SEGMENT_PATH_LEN];
        char tmp_path[SEGMENT_PATH_LEN];
        segment_meta_path_for_index(meta_path, sizeof(meta_path), found_index);
        segment_tmp_meta_path_for_index(tmp_path, sizeof(tmp_path), found_index);
        bool meta_exists = false;
        bool tmp_exists = false;
        struct stat revalidated_stat;
        if (path_presence(meta_path, &meta_exists) != ESP_OK ||
            path_presence(tmp_path, &tmp_exists) != ESP_OK ||
            meta_exists ||
            tmp_exists ||
            stat(found_path, &revalidated_stat) != 0 ||
            !S_ISREG(revalidated_stat.st_mode) ||
            revalidated_stat.st_size != 0)
        {
            ESP_LOGE(TAG,
                     "Preserving interrupted WAV after zero-byte cleanup revalidation failed path=%s segment_index=%" PRIu32,
                     found_path,
                     found_index);
            storage_unlock();
            return ESP_OK;
        }
        if (remove(found_path) != 0)
        {
            ESP_LOGE(TAG,
                     "Failed to remove interrupted empty active WAV path=%s segment_index=%" PRIu32,
                     found_path,
                     found_index);
            storage_unlock();
            return ESP_FAIL;
        }
        ESP_LOGW(TAG,
                 "recovery_event=interrupted_zero_data_placeholder_removed event_monotonic_ms=%" PRIu64 " path=%s segment_index=%" PRIu32,
                 recorder_monotonic_ms(),
                 found_path,
                 found_index);
    }
}

static esp_err_t inspect_segment_namespace_locked(bool log_blocker, bool *clear)
{
    if (clear == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *clear = false;

    if (active_storage_path[0] != '\0' || upload_storage_path[0] != '\0')
    {
        if (log_blocker)
        {
            ESP_LOGW(TAG, "Recording start blocked by active storage reservation");
        }
        return ESP_OK;
    }

    DIR *dir = opendir(SEGMENT_STORAGE_ROOT);
    if (dir == NULL)
    {
        return ESP_FAIL;
    }

    struct dirent *entry = NULL;
    int scan_errno = 0;
    while (1)
    {
        errno = 0;
        entry = readdir(dir);
        if (entry == NULL)
        {
            scan_errno = errno;
            break;
        }

        uint32_t segment_index = 0;
        if (parse_segment_wav_name(entry->d_name, &segment_index) ||
            parse_segment_meta_name(entry->d_name, &segment_index) ||
            parse_segment_tmp_meta_name(entry->d_name, &segment_index))
        {
            if (log_blocker)
            {
                ESP_LOGW(TAG,
                         "Recording start blocked by pending segment artifact name=%s segment_index=%" PRIu32,
                         entry->d_name,
                         segment_index);
            }
            break;
        }
    }
    bool found_artifact = entry != NULL;
    closedir(dir);
    if (!found_artifact && scan_errno != 0)
    {
        return ESP_FAIL;
    }
    *clear = !found_artifact;
    return ESP_OK;
}

static esp_err_t ensure_no_segment_artifacts_locked(void)
{
    bool clear = false;
    esp_err_t ret = inspect_segment_namespace_locked(true, &clear);
    if (ret != ESP_OK)
    {
        return ret;
    }
    return clear ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t refresh_namespace_cache(void)
{
    bool clear = false;
    storage_lock();
    esp_err_t ret = inspect_segment_namespace_locked(false, &clear);
    segment_lock();
    ui_namespace_state_known = ret == ESP_OK;
    ui_namespace_clear = ret == ESP_OK && clear && !recorder_active && !accepting;
    segment_unlock();
    storage_unlock();
    return ret;
}

static esp_err_t open_active_segment(uint32_t segment_index)
{
    reset_writer_timing(segment_index);
    memset(&active_segment, 0, sizeof(active_segment));
    active_segment.segment_index = segment_index;
    active_segment.segment_start_ms = segment_start_ms_for_index(segment_index);
    segment_wav_path(active_segment.path, sizeof(active_segment.path), segment_index);

    char meta_path[SEGMENT_PATH_LEN];
    char tmp_path[SEGMENT_PATH_LEN];
    segment_meta_path_for_index(meta_path, sizeof(meta_path), segment_index);
    segment_tmp_meta_path_for_index(tmp_path, sizeof(tmp_path), segment_index);

    bool wav_exists = false;
    bool meta_exists = false;
    bool tmp_exists = false;
    storage_lock();
    if (path_presence(active_segment.path, &wav_exists) != ESP_OK ||
        path_presence(meta_path, &meta_exists) != ESP_OK ||
        path_presence(tmp_path, &tmp_exists) != ESP_OK)
    {
        storage_unlock();
        segment_lock();
        recorder_stats.storage_overflow_count++;
        segment_unlock();
        return ESP_FAIL;
    }

    if ((upload_storage_path[0] != '\0' &&
         strcmp(upload_storage_path, active_segment.path) == 0) ||
        wav_exists || meta_exists || tmp_exists)
    {
        ESP_LOGE(TAG,
                 "Refusing to reuse pending audio segment slot path=%s segment_index=%" PRIu32,
                 active_segment.path,
                 segment_index);
        storage_unlock();
        segment_lock();
        recorder_stats.storage_overflow_count++;
        segment_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    snprintf(active_storage_path, sizeof(active_storage_path), "%s", active_segment.path);
    storage_unlock();
    segment_lock();
    ui_namespace_state_known = true;
    ui_namespace_clear = false;
    segment_unlock();

    active_segment.fp = fopen(active_segment.path, "wb");
    if (active_segment.fp == NULL)
    {
        ESP_LOGE(TAG, "Failed to open audio segment: %s", active_segment.path);
        storage_lock();
        active_storage_path[0] = '\0';
        storage_unlock();
        segment_lock();
        recorder_stats.local_gap_count++;
        segment_unlock();
        return ESP_FAIL;
    }

    esp_err_t ret = write_wav_header(active_segment.fp, 0);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to write placeholder segment WAV header");
        fclose(active_segment.fp);
        active_segment.fp = NULL;
        segment_lock();
        recorder_stats.local_gap_count++;
        segment_unlock();
        return ret;
    }

    segment_lock();
    recorder_stats.segments_started++;
    recorder_stats.last_segment_index = segment_index;
    segment_unlock();
    ESP_LOGI(TAG, "Started audio segment run_id=%s segment_index=%" PRIu32 " path=%s",
             recorder_stats.run_id,
             segment_index,
             active_segment.path);
    return ESP_OK;
}

static esp_err_t enqueue_finalized_segment(const upload_segment_t *segment)
{
    if (upload_queue == NULL)
    {
        recorder_stats.queue_overflow_count++;
        ESP_LOGW(TAG,
                 "Audio segment upload queue unavailable; durable file remains pending path=%s segment_index=%" PRIu32,
                 segment->path,
                 segment->segment_index);
        return ESP_OK;
    }

    if (xQueueSend(upload_queue, segment, 0) != pdPASS)
    {
        recorder_stats.queue_overflow_count++;
        ESP_LOGW(TAG,
                 "Audio segment upload queue full; durable file remains pending path=%s segment_index=%" PRIu32,
                 segment->path,
                 segment->segment_index);
        return ESP_OK;
    }

    recorder_stats.segments_enqueued++;
    return ESP_OK;
}

static esp_err_t finalize_active_segment(bool enqueue)
{
    if (active_segment.fp == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    storage_lock();
    if (active_storage_path[0] == '\0' ||
        strcmp(active_storage_path, active_segment.path) != 0)
    {
        storage_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    storage_unlock();

    uint32_t data_bytes = active_segment.data_bytes;
    esp_err_t ret = ESP_OK;
    int64_t timing_start_us = esp_timer_get_time();
    if (fseek(active_segment.fp, 0, SEEK_SET) != 0)
    {
        ret = ESP_FAIL;
    }
    else
    {
        ret = write_wav_header(active_segment.fp, data_bytes);
    }
    active_writer_timing.header_us = recorder_elapsed_us(timing_start_us);

    if (ret == ESP_OK)
    {
        timing_start_us = esp_timer_get_time();
        if (fflush(active_segment.fp) != 0)
        {
            ret = ESP_FAIL;
        }
        active_writer_timing.flush_us = recorder_elapsed_us(timing_start_us);
    }
    if (ret == ESP_OK)
    {
        timing_start_us = esp_timer_get_time();
        if (fsync(fileno(active_segment.fp)) != 0)
        {
            ret = ESP_FAIL;
        }
        active_writer_timing.fsync_us = recorder_elapsed_us(timing_start_us);
    }
    timing_start_us = esp_timer_get_time();
    if (fclose(active_segment.fp) != 0)
    {
        ret = ESP_FAIL;
    }
    active_writer_timing.close_us = recorder_elapsed_us(timing_start_us);
    active_segment.fp = NULL;

    if (ret != ESP_OK)
    {
        segment_lock();
        recorder_stats.local_gap_count++;
        segment_unlock();
        ESP_LOGE(TAG,
                 "Failed to finalize segment run_id=%s segment_index=%" PRIu32,
                 recorder_stats.run_id,
                 active_segment.segment_index);
        return ret;
    }

    if (!enqueue || data_bytes == 0)
    {
        if (remove_path_if_present(active_segment.path) != ESP_OK)
        {
            ret = ESP_FAIL;
            segment_lock();
            recorder_stats.local_gap_count++;
            segment_unlock();
        }
        storage_lock();
        if (ret == ESP_OK)
        {
            active_storage_path[0] = '\0';
        }
        storage_unlock();
        if (ret == ESP_OK)
        {
            ret = refresh_namespace_cache();
        }
        return ret;
    }

    upload_segment_t upload = {0};
    snprintf(upload.path, sizeof(upload.path), "%s", active_segment.path);
    upload.segment_index = active_segment.segment_index;
    upload.segment_start_ms = active_segment.segment_start_ms;
    upload.data_bytes = data_bytes;
    upload.duration_ms = (uint32_t)(((uint64_t)data_bytes * 1000ULL) / BYTES_PER_SECOND);
    segment_lock();
    snprintf(upload.run_id, sizeof(upload.run_id), "%s", recorder_stats.run_id);
    upload.local_gap_count = recorder_stats.local_gap_count;
    upload.storage_overflow_count = recorder_stats.storage_overflow_count;
    upload.upload_retry_count = recorder_stats.upload_retry_count;
    segment_unlock();

    timing_start_us = esp_timer_get_time();
    ret = write_segment_metadata_once(&upload);
    active_writer_timing.metadata_us = recorder_elapsed_us(timing_start_us);
    if (ret != ESP_OK)
    {
        segment_lock();
        recorder_stats.local_gap_count++;
        segment_unlock();
        ESP_LOGE(TAG,
                 "Failed to persist segment metadata run_id=%s segment_index=%" PRIu32,
                 upload.run_id,
                 upload.segment_index);
        return ret;
    }

    segment_lock();
    recorder_stats.segments_finalized++;
    segment_unlock();
    storage_lock();
    active_storage_path[0] = '\0';
    uint64_t finalized_event_monotonic_ms = recorder_monotonic_ms();
    storage_unlock();
    segment_lock();
    ret = enqueue_finalized_segment(&upload);
    audio_segment_recorder_stats_t stats = recorder_stats;
    segment_unlock();
    ESP_LOGI(TAG,
             "segment_event=finalized event_monotonic_ms=%" PRIu64 " run_id=%s segment_index=%" PRIu32 " finalized_count=%" PRIu32 " acked_count=%" PRIu32 " pending_count=%" PRIu32 " duration_ms=%" PRIu32 " data_bytes=%" PRIu32,
             finalized_event_monotonic_ms,
             upload.run_id,
             upload.segment_index,
             stats.segments_finalized,
             stats.segments_uploaded,
             stats.segments_finalized > stats.segments_uploaded
                 ? stats.segments_finalized - stats.segments_uploaded
                 : 0,
             upload.duration_ms,
             upload.data_bytes);
    return ret;
}

static esp_err_t rotate_active_segment(writer_segment_timing_t *completed_timing)
{
    if (completed_timing == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t next_index = active_segment.segment_index + 1;
    esp_err_t ret = finalize_active_segment(true);
    if (ret != ESP_OK)
    {
        return ret;
    }

    *completed_timing = active_writer_timing;
    int64_t open_start_us = esp_timer_get_time();
    esp_err_t open_ret = open_active_segment(next_index);
    completed_timing->next_segment_open_us = recorder_elapsed_us(open_start_us);
    return open_ret;
}

static void latch_writer_result(esp_err_t result)
{
    if (result == ESP_OK)
    {
        return;
    }

    segment_lock();
    if (writer_result == ESP_OK)
    {
        writer_result = result;
    }
    accepting = false;
    segment_unlock();
}

static void close_unfinished_active_segment(void)
{
    if (active_segment.fp != NULL)
    {
        int64_t close_start_us = esp_timer_get_time();
        (void)fclose(active_segment.fp);
        active_writer_timing.close_us += recorder_elapsed_us(close_start_us);
        active_segment.fp = NULL;
    }
}

static esp_err_t write_ring_batch_to_active_segment(
    const uint8_t *batch,
    uint32_t requested_slots,
    uint32_t *written_slots,
    writer_segment_timing_t *completed_timing)
{
    if (batch == NULL ||
        requested_slots == 0 ||
        requested_slots > SEGMENT_WRITER_MAX_BATCH_SLOTS ||
        written_slots == NULL ||
        completed_timing == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (active_segment.fp == NULL)
    {
        return ESP_ERR_INVALID_STATE;
    }

    *written_slots = 0;
    uint32_t batch_slots = requested_slots;
    size_t batch_bytes = (size_t)batch_slots * PCM_RING_SLOT_BYTES;
    int64_t timing_start_us = esp_timer_get_time();
    bool can_accept = false;
    esp_err_t capacity_ret = storage_can_accept(batch_bytes, &can_accept);
    if (capacity_ret == ESP_OK && !can_accept && batch_slots > 1)
    {
        batch_slots = 1;
        batch_bytes = PCM_RING_SLOT_BYTES;
        capacity_ret = storage_can_accept(batch_bytes, &can_accept);
    }
    timing_accumulate(&active_writer_timing.storage_can_accept_total_us,
                      &active_writer_timing.storage_can_accept_max_us,
                      recorder_elapsed_us(timing_start_us));
    active_writer_timing.slot_count += batch_slots;
    if (capacity_ret != ESP_OK || !can_accept)
    {
        segment_lock();
        recorder_stats.storage_overflow_count++;
        recorder_stats.local_gap_count++;
        segment_unlock();
        return ESP_ERR_NO_MEM;
    }

    timing_start_us = esp_timer_get_time();
    errno = 0;
    size_t written = fwrite(batch, 1, batch_bytes, active_segment.fp);
    int saved_errno = errno;
    int stream_error = ferror(active_segment.fp);
    timing_accumulate(&active_writer_timing.fwrite_total_us,
                      &active_writer_timing.fwrite_max_us,
                      recorder_elapsed_us(timing_start_us));
    if (written != batch_bytes)
    {
        ESP_LOGE(TAG,
                 "Segment fwrite failed requested_bytes=%zu returned_bytes=%zu ferror=%d errno=%d",
                 batch_bytes,
                 written,
                 stream_error,
                 saved_errno);
        segment_lock();
        recorder_stats.local_gap_count++;
        segment_unlock();
        return ESP_FAIL;
    }
    active_segment.data_bytes += (uint32_t)batch_bytes;
    *written_slots = batch_slots;

    uint32_t target_bytes = (uint32_t)CONFIG_AUDIO_SEGMENT_SECONDS * BYTES_PER_SECOND;
    return active_segment.data_bytes >= target_bytes
               ? rotate_active_segment(completed_timing)
               : ESP_OK;
}

static void segment_writer_task(void *pvParameters)
{
    (void)pvParameters;
    bool terminal_complete = false;

    while (1)
    {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (terminal_complete)
        {
            segment_lock();
            bool stop_requested = !recorder_active;
            segment_unlock();
            if (stop_requested)
            {
                (void)ulTaskNotifyTake(pdTRUE, 0);
                xSemaphoreGive(writer_stop_semaphore);
                terminal_complete = false;
            }
            continue;
        }

        while (1)
        {
            const uint8_t *batch = NULL;
            uint32_t batch_slots = 0;
            bool finalize = false;

            segment_lock();
            if (ring_count > 0 && active_segment.fp != NULL)
            {
                uint32_t target_bytes =
                    (uint32_t)CONFIG_AUDIO_SEGMENT_SECONDS * BYTES_PER_SECOND;
                uint32_t remaining_bytes =
                    active_segment.data_bytes < target_bytes
                        ? target_bytes - active_segment.data_bytes
                        : 0;
                uint32_t segment_remaining_slots =
                    (remaining_bytes + PCM_RING_SLOT_BYTES - 1) / PCM_RING_SLOT_BYTES;
                uint32_t contiguous_slots = PCM_RING_SLOT_COUNT - ring_tail;
                uint32_t batch_limit = SEGMENT_WRITER_MAX_BATCH_SLOTS;
                if (batch_limit > segment_remaining_slots)
                {
                    batch_limit = segment_remaining_slots;
                }
                if (batch_limit > contiguous_slots)
                {
                    batch_limit = contiguous_slots;
                }

                if (batch_limit > 0 && (!accepting || ring_count >= batch_limit))
                {
                    batch_slots = ring_count < batch_limit ? ring_count : batch_limit;
                    batch = pcm_ring + ((size_t)ring_tail * PCM_RING_SLOT_BYTES);
                }
            }
            else if (ring_count == 0 && !accepting && active_segment.fp != NULL)
            {
                finalize = true;
            }
            segment_unlock();

            if (batch != NULL)
            {
                writer_segment_timing_t completed_timing = {0};
                uint32_t written_slots = 0;
                esp_err_t ret = write_ring_batch_to_active_segment(
                    batch,
                    batch_slots,
                    &written_slots,
                    &completed_timing);
                writer_segment_timing_t *sampled_timing =
                    completed_timing.segment_index != 0
                        ? &completed_timing
                        : &active_writer_timing;

                segment_lock();
                if (ring_count > sampled_timing->ring_high_water_slots)
                {
                    sampled_timing->ring_high_water_slots = ring_count;
                }
                if (ret == ESP_OK)
                {
                    ring_tail = (ring_tail + written_slots) % PCM_RING_SLOT_COUNT;
                    ring_count -= written_slots;
                }
                segment_unlock();

                if (completed_timing.segment_index != 0)
                {
                    emit_writer_timing(&completed_timing,
                                       ESP_OK,
                                       true,
                                       ret);
                }
                if (ret != ESP_OK)
                {
                    latch_writer_result(ret);
                    if (ret == ESP_ERR_NO_MEM && active_segment.fp != NULL)
                    {
                        latch_writer_result(finalize_active_segment(true));
                    }
                    close_unfinished_active_segment();
                    emit_writer_timing(&active_writer_timing, ret, false, ESP_OK);
                    segment_lock();
                    bool stop_requested = !recorder_active;
                    segment_unlock();
                    if (stop_requested)
                    {
                        (void)ulTaskNotifyTake(pdTRUE, 0);
                        xSemaphoreGive(writer_stop_semaphore);
                    }
                    else
                    {
                        terminal_complete = true;
                    }
                    break;
                }

                continue;
            }

            if (finalize)
            {
                esp_err_t ret = finalize_active_segment(true);
                emit_writer_timing(&active_writer_timing, ret, false, ESP_OK);
                latch_writer_result(ret);
                segment_lock();
                bool stop_requested = !recorder_active;
                segment_unlock();
                if (stop_requested)
                {
                    (void)ulTaskNotifyTake(pdTRUE, 0);
                    xSemaphoreGive(writer_stop_semaphore);
                }
                else
                {
                    terminal_complete = true;
                }
            }
            break;
        }
    }
}

static esp_err_t load_and_hash_wav(const upload_segment_t *segment,
                                   uint8_t *scratch,
                                   size_t scratch_len,
                                   uint8_t *snapshot,
                                   size_t snapshot_capacity,
                                   char hex[65],
                                   size_t *snapshot_len)
{
    if (segment == NULL || scratch == NULL || scratch_len == 0 ||
        snapshot == NULL || hex == NULL || snapshot_len == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *snapshot_len = 0;

    uint64_t expected_size = (uint64_t)WAV_HEADER_SIZE + segment->data_bytes;
    if (expected_size > snapshot_capacity || expected_size > (uint64_t)INT_MAX)
    {
        ESP_LOGE(TAG,
                 "Preserving unsupported oversized finalized WAV run_id=%s segment_index=%" PRIu32 " file_bytes=%" PRIu64 " snapshot_capacity=%zu",
                 segment->run_id[0] != '\0' ? segment->run_id : "unknown",
                 segment->segment_index,
                 expected_size,
                 snapshot_capacity);
        return ESP_ERR_INVALID_SIZE;
    }

    FILE *fp = fopen(segment->path, "rb");
    if (fp == NULL)
    {
        return ESP_FAIL;
    }

    psa_hash_operation_t operation = PSA_HASH_OPERATION_INIT;
    psa_status_t status = psa_crypto_init();
    if (status != PSA_SUCCESS)
    {
        goto fail;
    }

    status = psa_hash_setup(&operation, PSA_ALG_SHA_256);
    if (status != PSA_SUCCESS)
    {
        goto fail;
    }

    size_t total = 0;
    const size_t expected_len = (size_t)expected_size;
    while (total < expected_len)
    {
        size_t remaining = expected_len - total;
        size_t chunk_len = remaining < scratch_len ? remaining : scratch_len;
        size_t read_len = fread(scratch, 1, chunk_len, fp);
        if (read_len != chunk_len)
        {
            goto fail;
        }
        status = psa_hash_update(&operation, scratch, read_len);
        if (status != PSA_SUCCESS)
        {
            goto fail;
        }
        memcpy(snapshot + total, scratch, read_len);
        total += read_len;
    }
    int trailing_byte = fgetc(fp);
    if (total != expected_len || trailing_byte != EOF || ferror(fp))
    {
        goto fail;
    }
    if (fclose(fp) != 0)
    {
        fp = NULL;
        goto fail;
    }
    fp = NULL;

    uint8_t digest[32];
    size_t digest_len = 0;
    status = psa_hash_finish(&operation, digest, sizeof(digest), &digest_len);
    if (status != PSA_SUCCESS || digest_len != sizeof(digest))
    {
        goto fail;
    }

    for (size_t i = 0; i < sizeof(digest); ++i)
    {
        snprintf(&hex[i * 2], 3, "%02x", digest[i]);
    }
    hex[64] = '\0';
    *snapshot_len = total;
    return ESP_OK;

fail:
    (void)psa_hash_abort(&operation);
    if (fp != NULL)
    {
        (void)fclose(fp);
    }
    return ESP_FAIL;
}

static void set_header_u32(esp_http_client_handle_t client, const char *key, uint32_t value)
{
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%" PRIu32, value);
    esp_http_client_set_header(client, key, buffer);
}

static void set_header_u64(esp_http_client_handle_t client, const char *key, uint64_t value)
{
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%" PRIu64, value);
    esp_http_client_set_header(client, key, buffer);
}

static void refresh_segment_counters(upload_segment_t *segment)
{
    if (segment == NULL)
    {
        return;
    }

    segment_lock();
    if (strcmp(recorder_stats.run_id, segment->run_id) == 0)
    {
        segment->local_gap_count = recorder_stats.local_gap_count;
        segment->storage_overflow_count = recorder_stats.storage_overflow_count;
        segment->upload_retry_count = recorder_stats.upload_retry_count;
    }
    segment_unlock();
}

static bool ack_matches_upload(const char *body,
                               size_t body_len,
                               const upload_segment_t *segment,
                               const char *sha256_hex)
{
    if (body == NULL || body_len == 0 || segment == NULL || sha256_hex == NULL ||
        memchr(body, '\0', body_len) != NULL)
    {
        return false;
    }

    const char *parse_end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(body,
                                            body_len + 1,
                                            &parse_end,
                                            true);
    if (root == NULL || parse_end != body + body_len)
    {
        cJSON_Delete(root);
        return false;
    }

    cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    cJSON *run_id = cJSON_GetObjectItemCaseSensitive(root, "run_id");
    cJSON *segment_index = cJSON_GetObjectItemCaseSensitive(root, "segment_index");
    cJSON *sha256 = cJSON_GetObjectItemCaseSensitive(root, "sha256");
    bool segment_index_matches = false;
    if (cJSON_IsNumber(segment_index))
    {
        double value = segment_index->valuedouble;
        if (value >= 1.0 && value <= (double)UINT32_MAX)
        {
            uint32_t integral_value = (uint32_t)value;
            segment_index_matches = (double)integral_value == value &&
                                    integral_value == segment->segment_index;
        }
    }
    bool matches = cJSON_IsString(type) &&
                   strcmp(type->valuestring, "SEGMENT_ACK") == 0 &&
                   cJSON_IsString(run_id) &&
                   strcmp(run_id->valuestring, segment->run_id) == 0 &&
                   segment_index_matches &&
                   cJSON_IsString(sha256) &&
                   strcmp(sha256->valuestring, sha256_hex) == 0;

    cJSON_Delete(root);
    return matches;
}

static esp_err_t upload_segment_file(upload_segment_t *segment,
                                     uploader_attempt_timing_t *timing,
                                     const uploader_task_context_t *context,
                                     bool *upload_attempt_started,
                                     bool *transport_timeout_detected)
{
    if (segment == NULL || timing == NULL || context == NULL ||
        context->scratch == NULL || context->snapshot == NULL ||
        SEGMENT_UPLOAD_IO_BUFFER_BYTES < SEGMENT_ACK_MAX_BYTES ||
        upload_attempt_started == NULL || transport_timeout_detected == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t *scratch = context->scratch;
    uint8_t *snapshot = context->snapshot;
    *upload_attempt_started = false;
    *transport_timeout_detected = false;
    if (!audio_segment_recorder_upload_enabled())
    {
        return ESP_ERR_INVALID_STATE;
    }
    refresh_segment_counters(segment);

    esp_err_t ret = wifi_manager_wait_connected(pdMS_TO_TICKS(SEGMENT_UPLOAD_WIFI_WAIT_MS));
    if (ret != ESP_OK)
    {
        return ret;
    }
    *upload_attempt_started = true;

    char sha256_hex[65] = {0};
    size_t snapshot_len = 0;
    int64_t timing_start_us = esp_timer_get_time();
    ret = load_and_hash_wav(segment,
                            scratch,
                            SEGMENT_UPLOAD_IO_BUFFER_BYTES,
                            snapshot,
                            (size_t)SEGMENT_UPLOAD_SNAPSHOT_BYTES,
                            sha256_hex,
                            &snapshot_len);
    timing->sha256_us = recorder_elapsed_us(timing_start_us);
    sample_uploader_stack_min(timing);
    if (ret != ESP_OK)
    {
        return ret;
    }
    const uint8_t *body_snapshot = snapshot;

    esp_http_client_config_t config = {
        .url = runtime_config_cloud_audio_segment_url(),
        .method = HTTP_METHOD_POST,
        .timeout_ms = SEGMENT_UPLOAD_HTTP_TIMEOUT_MS,
    };
    timing_start_us = esp_timer_get_time();
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL)
    {
        timing->http_open_header_us = recorder_elapsed_us(timing_start_us);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(client, "Content-Type", "audio/wav");
    esp_http_client_set_header(client, "X-Device-Id", runtime_config_device_id());
    esp_http_client_set_header(client, "X-Run-Id", segment->run_id);
    esp_http_client_set_header(client, "X-Content-Sha256", sha256_hex);
    esp_http_client_set_header(client, "X-Collection-Token", runtime_config_collection_token());
    set_header_u32(client, "X-Segment-Index", segment->segment_index);
    set_header_u64(client, "X-Segment-Start-Ms", segment->segment_start_ms);
    set_header_u32(client, "X-Sample-Rate", SAMPLE_RATE);
    set_header_u32(client, "X-Channels", CHANNELS);
    set_header_u32(client, "X-Bits-Per-Sample", BITS_PER_SAMPLE);
    set_header_u32(client, "X-Device-Local-Gap-Count", segment->local_gap_count);
    set_header_u32(client, "X-Device-Storage-Overflow-Count", segment->storage_overflow_count);
    set_header_u32(client, "X-Upload-Retry-Count", segment->upload_retry_count);

    ret = esp_http_client_open(client, (int)snapshot_len);
    timing->http_open_header_us = recorder_elapsed_us(timing_start_us);
    sample_uploader_stack_min(timing);
    if (ret == ESP_OK)
    {
        size_t total_written = 0;
        while (total_written < snapshot_len)
        {
            size_t remaining = snapshot_len - total_written;
            size_t body_len = remaining < SEGMENT_UPLOAD_IO_BUFFER_BYTES
                                  ? remaining
                                  : SEGMENT_UPLOAD_IO_BUFFER_BYTES;
            memcpy(scratch, body_snapshot + total_written, body_len);
            errno = 0;
            timing_start_us = esp_timer_get_time();
            int written = esp_http_client_write(client, (const char *)scratch, body_len);
            int write_errno = written < 0 ? errno : 0;
            uint64_t write_elapsed_us = recorder_elapsed_us(timing_start_us);
            timing->socket_write_total_us += write_elapsed_us;
            timing->socket_write_call_count++;
            timing->socket_write_last_return = written;
            timing->socket_write_errno = write_errno;
            if (write_elapsed_us > timing->socket_write_max_us)
            {
                timing->socket_write_max_us = write_elapsed_us;
            }
            if (write_elapsed_us > SEGMENT_UPLOAD_SOCKET_WRITE_OVER_1S_US)
            {
                timing->socket_write_over_1s_count++;
            }
            if (written < 0 || (size_t)written != body_len)
            {
                timing->socket_write_failed_call_ordinal =
                    timing->socket_write_call_count;
                bool write_timed_out =
                    written == 0 ||
                    (written < 0 &&
                     (write_errno == EAGAIN || write_errno == EWOULDBLOCK ||
                      write_errno == ETIMEDOUT));
                if (write_timed_out)
                {
                    *transport_timeout_detected = true;
                    ret = ESP_ERR_TIMEOUT;
                }
                else
                {
                    ret = ESP_FAIL;
                }
                break;
            }
            timing->socket_write_completed_bytes += body_len;
            total_written += body_len;
        }
        sample_uploader_stack_min(timing);

        if (ret == ESP_OK)
        {
            timing_start_us = esp_timer_get_time();
            int64_t content_length = esp_http_client_fetch_headers(client);
            if (content_length == -ESP_ERR_HTTP_EAGAIN)
            {
                ESP_LOGW(TAG,
                         "Segment upload response headers timed out run_id=%s segment_index=%" PRIu32,
                         segment->run_id,
                         segment->segment_index);
                *transport_timeout_detected = true;
                ret = ESP_ERR_TIMEOUT;
            }
            else if (content_length < 0)
            {
                ESP_LOGW(TAG,
                         "Segment upload response headers failed run_id=%s segment_index=%" PRIu32,
                         segment->run_id,
                         segment->segment_index);
                ret = ESP_FAIL;
            }
            else
            {
                int status = esp_http_client_get_status_code(client);
                if (status < 200 || status >= 300)
                {
                    ESP_LOGW(TAG,
                             "Segment upload rejected status=%d run_id=%s segment_index=%" PRIu32,
                             status,
                             segment->run_id,
                             segment->segment_index);
                    ret = ESP_FAIL;
                }
                else if (content_length > SEGMENT_ACK_MAX_BYTES - 1)
                {
                    ESP_LOGW(TAG,
                             "Segment upload SEGMENT_ACK body too large length=%" PRId64 " run_id=%s segment_index=%" PRIu32,
                             content_length,
                             segment->run_id,
                             segment->segment_index);
                    ret = ESP_FAIL;
                }
                else
                {
                    int response_len = esp_http_client_read(client,
                                                            (char *)scratch,
                                                            SEGMENT_ACK_MAX_BYTES - 1);
                    if (response_len == -ESP_ERR_HTTP_EAGAIN)
                    {
                        ESP_LOGW(TAG,
                                 "Segment upload ACK body timed out run_id=%s segment_index=%" PRIu32,
                                 segment->run_id,
                                 segment->segment_index);
                        *transport_timeout_detected = true;
                        ret = ESP_ERR_TIMEOUT;
                    }
                    else if (response_len <= 0)
                    {
                        ESP_LOGW(TAG,
                                 "Segment upload returned no SEGMENT_ACK body run_id=%s segment_index=%" PRIu32,
                                 segment->run_id,
                                 segment->segment_index);
                        ret = ESP_FAIL;
                    }
                    else
                    {
                        scratch[response_len] = '\0';
                        if (!esp_http_client_is_complete_data_received(client))
                        {
                            ESP_LOGW(TAG,
                                     "Segment upload returned an incomplete SEGMENT_ACK body run_id=%s segment_index=%" PRIu32,
                                     segment->run_id,
                                     segment->segment_index);
                            ret = ESP_FAIL;
                        }
                        else if (!ack_matches_upload((const char *)scratch,
                                                     (size_t)response_len,
                                                     segment,
                                                     sha256_hex))
                        {
                            ESP_LOGW(TAG,
                                     "Segment upload ACK mismatch run_id=%s segment_index=%" PRIu32,
                                     segment->run_id,
                                     segment->segment_index);
                            ret = ESP_FAIL;
                        }
                    }
                }
            }
            timing->response_ack_read_us = recorder_elapsed_us(timing_start_us);
            sample_uploader_stack_min(timing);
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ret;
}

static void release_upload_path(const char *path)
{
    storage_lock();
    if (path != NULL && upload_storage_path[0] != '\0' &&
        strcmp(upload_storage_path, path) == 0)
    {
        upload_storage_path[0] = '\0';
    }
    storage_unlock();
}

static esp_err_t reserve_segment_for_upload(upload_segment_t *segment)
{
    if (segment == NULL || segment->segment_index == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    char expected_path[SEGMENT_PATH_LEN];
    segment_wav_path(expected_path, sizeof(expected_path), segment->segment_index);
    if (segment->path[0] != '\0' && strcmp(segment->path, expected_path) != 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    bool has_queued_identity = segment->run_id[0] != '\0';
    storage_lock();
    if (upload_storage_path[0] != '\0')
    {
        storage_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    if (active_storage_path[0] != '\0' &&
        strcmp(active_storage_path, expected_path) == 0)
    {
        ESP_LOGE(TAG,
                 "Refusing to upload active WAV path=%s segment_index=%" PRIu32,
                 expected_path,
                 segment->segment_index);
        storage_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    snprintf(upload_storage_path, sizeof(upload_storage_path), "%s", expected_path);
    storage_unlock();

    upload_segment_t persisted = {0};
    esp_err_t ret = load_pending_segment(segment->segment_index, &persisted);
    if (ret != ESP_OK ||
        (has_queued_identity && !segment_identity_matches(segment, &persisted)))
    {
        if (ret == ESP_OK && has_queued_identity)
        {
            ESP_LOGW(TAG,
                     "Discarding stale queued segment identity run_id=%s segment_index=%" PRIu32,
                     segment->run_id,
                     segment->segment_index);
            ret = ESP_ERR_INVALID_STATE;
        }
        release_upload_path(expected_path);
        return ret;
    }

    if (!has_queued_identity)
    {
        *segment = persisted;
    }
    return ESP_OK;
}

static void release_upload_reservation(const upload_segment_t *segment)
{
    release_upload_path(segment != NULL ? segment->path : NULL);
}

static esp_err_t cleanup_acked_segment(const upload_segment_t *segment)
{
    if (segment == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    char meta_path[SEGMENT_PATH_LEN];
    char tmp_path[SEGMENT_PATH_LEN];
    segment_meta_path_for_upload(segment, meta_path, sizeof(meta_path));
    segment_tmp_meta_path_for_index(tmp_path, sizeof(tmp_path), segment->segment_index);

    storage_lock();
    if (upload_storage_path[0] == '\0' ||
        strcmp(upload_storage_path, segment->path) != 0 ||
        (active_storage_path[0] != '\0' &&
         strcmp(active_storage_path, segment->path) == 0))
    {
        storage_unlock();
        return ESP_ERR_INVALID_STATE;
    }

    if (remove_path_if_present(segment->path) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to delete ACKed segment WAV: %s", segment->path);
        storage_unlock();
        return ESP_FAIL;
    }
    if (remove_path_if_present(meta_path) != ESP_OK ||
        remove_path_if_present(tmp_path) != ESP_OK)
    {
        ESP_LOGW(TAG,
                 "Failed to finish ACKed segment metadata cleanup segment_index=%" PRIu32,
                 segment->segment_index);
        storage_unlock();
        return ESP_FAIL;
    }

    upload_storage_path[0] = '\0';
    bool namespace_clear = false;
    esp_err_t namespace_ret = inspect_segment_namespace_locked(false, &namespace_clear);
    if (namespace_ret != ESP_OK)
    {
        snprintf(upload_storage_path, sizeof(upload_storage_path), "%s", segment->path);
    }
    segment_lock();
    ui_namespace_state_known = namespace_ret == ESP_OK;
    ui_namespace_clear = namespace_ret == ESP_OK && namespace_clear &&
                         !recorder_active && !accepting;
    segment_unlock();
    storage_unlock();
    if (namespace_ret != ESP_OK)
    {
        return namespace_ret;
    }

    uint64_t cleanup_event_monotonic_ms = recorder_monotonic_ms();
    ESP_LOGI(TAG,
             "segment_event=segment_cleanup_complete event_monotonic_ms=%" PRIu64 " run_id=%s segment_index=%" PRIu32,
             cleanup_event_monotonic_ms,
             segment->run_id,
             segment->segment_index);
    return ESP_OK;
}

static esp_err_t find_next_pending_segment(upload_segment_t *segment)
{
    if (segment == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    DIR *dir = opendir(SEGMENT_STORAGE_ROOT);
    if (dir == NULL)
    {
        return ESP_FAIL;
    }

    bool found = false;
    uint32_t found_index = UINT32_MAX;

    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL)
    {
        uint32_t segment_index = 0;
        if (!parse_segment_wav_name(entry->d_name, &segment_index) &&
            !parse_segment_meta_name(entry->d_name, &segment_index) &&
            !parse_segment_tmp_meta_name(entry->d_name, &segment_index))
        {
            continue;
        }
        if (segment_index >= found_index)
        {
            continue;
        }

        char candidate_path[SEGMENT_PATH_LEN];
        segment_wav_path(candidate_path, sizeof(candidate_path), segment_index);
        storage_lock();
        bool is_active = active_storage_path[0] != '\0' &&
                         strcmp(active_storage_path, candidate_path) == 0;
        storage_unlock();
        if (is_active)
        {
            continue;
        }

        found = true;
        found_index = segment_index;
    }

    closedir(dir);
    if (!found)
    {
        return ESP_ERR_NOT_FOUND;
    }

    memset(segment, 0, sizeof(*segment));
    segment->segment_index = found_index;
    segment_wav_path(segment->path, sizeof(segment->path), found_index);
    return ESP_OK;
}

static void upload_segment_until_acked(upload_segment_t *segment,
                                       uint64_t initial_filesystem_scan_us,
                                       const uploader_task_context_t *context)
{
    if (segment == NULL || context == NULL ||
        context->scratch == NULL || context->snapshot == NULL)
    {
        return;
    }

    bool filesystem_scan_performed = true;
    uint64_t filesystem_scan_us = initial_filesystem_scan_us;
    uint32_t retry_number = 0;
    bool connected_timeout_fast_retry_used = false;
    while (1)
    {
        uploader_attempt_timing_t timing = {
            .filesystem_scan_performed = filesystem_scan_performed,
            .filesystem_scan_us = filesystem_scan_us,
            .uploader_task_min_free_stack_bytes = UINT32_MAX,
        };
        sample_uploader_stack_min(&timing);
        int64_t attempt_start_us = esp_timer_get_time();
        int64_t stage_start_us = esp_timer_get_time();
        esp_err_t reserve_ret = reserve_segment_for_upload(segment);
        timing.reservation_validation_us = recorder_elapsed_us(stage_start_us);
        sample_uploader_stack_min(&timing);
        if (reserve_ret != ESP_OK)
        {
            segment_lock();
            clear_matching_upload_target_locked(segment);
            segment_unlock();
            timing.total_attempt_us =
                timing.filesystem_scan_us + recorder_elapsed_us(attempt_start_us);
            emit_uploader_timing(segment, &timing, retry_number, reserve_ret);
            ESP_LOGW(TAG,
                     "Pending segment is no longer upload-eligible run_id=%s segment_index=%" PRIu32 " error=%s",
                     segment->run_id,
                     segment->segment_index,
                     esp_err_to_name(reserve_ret));
            break;
        }
        publish_upload_target(segment);

        bool upload_attempt_started = false;
        bool transport_timeout_detected = false;
        esp_err_t ret = upload_segment_file(segment,
                                            &timing,
                                            context,
                                            &upload_attempt_started,
                                            &transport_timeout_detected);
        if (ret == ESP_OK)
        {
            bool same_run = false;
            uint32_t finalized_count = 0;
            uint32_t acked_count = 0;
            uint32_t pending_count = 0;
            uint64_t ack_event_monotonic_ms = 0;
            segment_lock();
            clear_matching_upload_error_locked(segment);
            clear_matching_upload_target_locked(segment);
            if (strcmp(recorder_stats.run_id, segment->run_id) == 0)
            {
                recorder_stats.segments_uploaded++;
                same_run = true;
                finalized_count = recorder_stats.segments_finalized;
                acked_count = recorder_stats.segments_uploaded;
                pending_count = pending_segment_count_locked();
                ack_event_monotonic_ms = recorder_monotonic_ms();
            }
            segment_unlock();
            if (same_run)
            {
                ESP_LOGI(TAG,
                         "segment_event=acked event_monotonic_ms=%" PRIu64 " run_id=%s segment_index=%" PRIu32 " finalized_count=%" PRIu32 " acked_count=%" PRIu32 " pending_count=%" PRIu32 " cleanup_complete=false",
                         ack_event_monotonic_ms,
                         segment->run_id,
                         segment->segment_index,
                         finalized_count,
                         acked_count,
                         pending_count);
            }
            else
            {
                ESP_LOGI(TAG,
                         "Recovery segment ACKed run_id=%s segment_index=%" PRIu32,
                         segment->run_id,
                         segment->segment_index);
            }
            while (1)
            {
                stage_start_us = esp_timer_get_time();
                esp_err_t cleanup_ret = cleanup_acked_segment(segment);
                timing.ack_cleanup_total_us += recorder_elapsed_us(stage_start_us);
                timing.ack_cleanup_attempts++;
                if (cleanup_ret == ESP_OK)
                {
                    break;
                }
                ESP_LOGW(TAG,
                         "ACKed segment cleanup will retry without another POST run_id=%s segment_index=%" PRIu32,
                         segment->run_id,
                         segment->segment_index);
                vTaskDelay(pdMS_TO_TICKS(SEGMENT_UPLOAD_STANDARD_RETRY_DELAY_MS));
            }
            sample_uploader_stack_min(&timing);
            timing.total_attempt_us =
                timing.filesystem_scan_us + recorder_elapsed_us(attempt_start_us);
            emit_uploader_timing(segment, &timing, retry_number, ESP_OK);
            break;
        }

        if (upload_attempt_started)
        {
            latch_upload_error(segment);
        }
        release_upload_reservation(segment);
        sample_uploader_stack_min(&timing);
        timing.total_attempt_us =
            timing.filesystem_scan_us + recorder_elapsed_us(attempt_start_us);
        emit_uploader_timing(segment, &timing, retry_number, ret);

        /* Bound the fast path to one connected timeout for this selected segment. */
        bool connected_timeout = upload_attempt_started &&
                                 transport_timeout_detected &&
                                 ret == ESP_ERR_TIMEOUT &&
                                 wifi_manager_is_connected();
        bool use_fast_retry = connected_timeout && !connected_timeout_fast_retry_used;
        uint32_t retry_delay_ms = use_fast_retry
                                      ? SEGMENT_UPLOAD_CONNECTED_TIMEOUT_RETRY_DELAY_MS
                                      : SEGMENT_UPLOAD_STANDARD_RETRY_DELAY_MS;
        const char *retry_policy = use_fast_retry
                                       ? "connected_timeout_fast"
                                       : "standard";
        if (use_fast_retry)
        {
            connected_timeout_fast_retry_used = true;
        }

        segment_lock();
        recorder_stats.upload_retry_count++;
        recorder_stats.upload_failure_count++;
        if (strcmp(recorder_stats.run_id, segment->run_id) == 0)
        {
            segment->local_gap_count = recorder_stats.local_gap_count;
            segment->storage_overflow_count = recorder_stats.storage_overflow_count;
            segment->upload_retry_count = recorder_stats.upload_retry_count;
        }
        else
        {
            segment->upload_retry_count++;
        }
        segment_unlock();
        ESP_LOGW(TAG,
                 "Segment upload failed; will retry run_id=%s segment_index=%" PRIu32 " error=%s retry_delay_ms=%" PRIu32 " retry_policy=%s",
                 segment->run_id,
                 segment->segment_index,
                 esp_err_to_name(ret),
                 retry_delay_ms,
                 retry_policy);
        filesystem_scan_performed = false;
        filesystem_scan_us = 0;
        retry_number++;
        vTaskDelay(pdMS_TO_TICKS(retry_delay_ms));
    }
}

static void upload_task(void *pvParameters)
{
    const uploader_task_context_t *context =
        (const uploader_task_context_t *)pvParameters;

    upload_segment_t queue_hint;
    while (1)
    {
        /* Queue entries are wake hints only; durable lowest-index selection is authoritative. */
        (void)xQueueReceive(upload_queue, &queue_hint, pdMS_TO_TICKS(1000));

        upload_segment_t segment = {0};
        int64_t scan_start_us = esp_timer_get_time();
        esp_err_t scan_ret = find_next_pending_segment(&segment);
        uint64_t scan_us = recorder_elapsed_us(scan_start_us);
        if (scan_ret != ESP_OK)
        {
            continue;
        }

        upload_segment_until_acked(&segment,
                                   scan_us,
                                   context);
    }
}

static esp_err_t ensure_upload_task(void)
{
    while (1)
    {
        bool start_task = false;
        taskENTER_CRITICAL(&runtime_init_spinlock);
        if (upload_task_started)
        {
            taskEXIT_CRITICAL(&runtime_init_spinlock);
            return ESP_OK;
        }
        if (!upload_task_starting)
        {
            upload_task_starting = true;
            start_task = true;
        }
        taskEXIT_CRITICAL(&runtime_init_spinlock);

        if (!start_task)
        {
            vTaskDelay(1);
            continue;
        }

        uint8_t *scratch = heap_caps_malloc(SEGMENT_UPLOAD_IO_BUFFER_BYTES,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        uint8_t *snapshot = heap_caps_malloc((size_t)SEGMENT_UPLOAD_SNAPSHOT_BYTES,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        TaskHandle_t new_task_handle = NULL;
        esp_err_t ret = ESP_OK;
        if (scratch == NULL || snapshot == NULL)
        {
            if (scratch == NULL)
            {
                ESP_LOGE(TAG,
                         "Failed to allocate %u-byte internal uploader I/O buffer",
                         (unsigned)SEGMENT_UPLOAD_IO_BUFFER_BYTES);
            }
            if (snapshot == NULL)
            {
                ESP_LOGE(TAG,
                         "Failed to allocate %" PRIu64 "-byte PSRAM uploader snapshot",
                         SEGMENT_UPLOAD_SNAPSHOT_BYTES);
            }
            ret = ESP_ERR_NO_MEM;
        }
        else
        {
            uploader_task_context.scratch = scratch;
            uploader_task_context.snapshot = snapshot;
            if (xTaskCreate(upload_task,
                            "seg_upload",
                            SEGMENT_UPLOAD_TASK_STACK_SIZE,
                            &uploader_task_context,
                            SEGMENT_UPLOAD_TASK_PRIORITY,
                            &new_task_handle) != pdPASS)
            {
                ret = ESP_ERR_NO_MEM;
            }
        }

        if (ret != ESP_OK)
        {
            if (scratch != NULL)
            {
                heap_caps_free(scratch);
            }
            if (snapshot != NULL)
            {
                heap_caps_free(snapshot);
            }
            memset(&uploader_task_context, 0, sizeof(uploader_task_context));
        }

        taskENTER_CRITICAL(&runtime_init_spinlock);
        if (ret == ESP_OK)
        {
            upload_task_handle = new_task_handle;
            upload_task_started = true;
        }
        upload_task_starting = false;
        taskEXIT_CRITICAL(&runtime_init_spinlock);
        return ret;
    }
}

esp_err_t audio_segment_recorder_start_pending_uploads(void)
{
    if (!audio_segment_recorder_upload_enabled())
    {
        ESP_LOGW(TAG, "Segment upload disabled by incomplete cloud upload config");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ensure_runtime_objects();
    if (ret != ESP_OK)
    {
        return ret;
    }

    ret = ensure_segment_storage();
    if (ret != ESP_OK)
    {
        return ret;
    }

    return ensure_upload_task();
}

esp_err_t audio_segment_recorder_init(void)
{
    esp_err_t ret = ensure_runtime_objects();
    if (ret != ESP_OK)
    {
        return ret;
    }

    ret = ensure_segment_storage();
    if (ret != ESP_OK)
    {
        return ret;
    }
    ret = cleanup_interrupted_empty_active_wavs();
    if (ret != ESP_OK)
    {
        return ret;
    }
    ret = refresh_namespace_cache();
    if (ret != ESP_OK)
    {
        return ret;
    }

    segment_lock();
    ui_initialized = true;
    segment_unlock();
    return ESP_OK;
}

esp_err_t audio_segment_recorder_start(void)
{
    esp_err_t ret = ensure_runtime_objects();
    if (ret != ESP_OK)
    {
        return ret;
    }

    ret = ensure_segment_storage();
    if (ret != ESP_OK)
    {
        return ret;
    }

    segment_lock();
    bool session_busy = recorder_active ||
                        accepting ||
                        ring_count != 0 ||
                        active_segment.fp != NULL;
    segment_unlock();
    if (session_busy)
    {
        return ESP_ERR_INVALID_STATE;
    }

    storage_lock();
    ret = ensure_no_segment_artifacts_locked();
    storage_unlock();
    if (ret != ESP_OK)
    {
        return ret;
    }

    bool can_accept = false;
    if (storage_can_accept(WAV_HEADER_SIZE + SEGMENT_STORAGE_START_PROBE_BYTES,
                           &can_accept) != ESP_OK ||
        !can_accept)
    {
        ESP_LOGE(TAG, "Not enough FATFS space to start segmented recording");
        return ESP_ERR_NO_MEM;
    }

    if (audio_segment_recorder_upload_enabled())
    {
        ret = ensure_upload_task();
        if (ret != ESP_OK)
        {
            return ret;
        }
    }

    segment_lock();
    if (recorder_active ||
        accepting ||
        ring_count != 0 ||
        active_segment.fp != NULL)
    {
        ret = ESP_ERR_INVALID_STATE;
    }
    else
    {
        memset(&recorder_stats, 0, sizeof(recorder_stats));
        session_start_time_us = -1;
        make_run_id(recorder_stats.run_id, sizeof(recorder_stats.run_id));
        ring_head = 0;
        ring_tail = 0;
        writer_result = ESP_OK;
        accepting = false;
        recorder_active = true;
        ui_current_session_started = true;
        ui_session_stopped = false;
        ui_namespace_state_known = true;
        ui_namespace_clear = false;
    }
    segment_unlock();

    if (ret == ESP_OK)
    {
        ret = open_active_segment(1);
    }

    if (ret == ESP_OK)
    {
        while (xSemaphoreTake(writer_stop_semaphore, 0) == pdTRUE)
        {
        }

        segment_lock();
        if (ring_count != 0)
        {
            ret = ESP_ERR_INVALID_STATE;
            recorder_active = false;
        }
        else
        {
            session_start_time_us = esp_timer_get_time();
            accepting = true;
        }
        segment_unlock();
    }
    else
    {
        segment_lock();
        recorder_active = false;
        accepting = false;
        if (writer_result == ESP_OK)
        {
            writer_result = ret;
        }
        segment_unlock();
    }

    ESP_LOGI(TAG,
             "Segmented recording %s run_id=%s segment_seconds=%d",
             ret == ESP_OK ? "started" : "failed",
             ret == ESP_OK ? recorder_stats.run_id : "none",
             CONFIG_AUDIO_SEGMENT_SECONDS);
    return ret;
}

esp_err_t audio_segment_recorder_write_pcm(const void *data, size_t len)
{
    if (data == NULL || len == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = ESP_OK;
    bool notify_writer = false;

    segment_lock();
    if (writer_result != ESP_OK)
    {
        ret = writer_result;
    }
    else if (!recorder_active || !accepting)
    {
        ret = ESP_ERR_INVALID_STATE;
    }
    else if (len != PCM_RING_SLOT_BYTES)
    {
        recorder_stats.local_gap_count++;
        writer_result = ESP_ERR_INVALID_SIZE;
        accepting = false;
        ret = writer_result;
        notify_writer = true;
    }
    else if (ring_count == PCM_RING_SLOT_COUNT)
    {
        recorder_stats.local_gap_count++;
        recorder_stats.storage_overflow_count++;
        writer_result = ESP_ERR_NO_MEM;
        accepting = false;
        ret = writer_result;
        notify_writer = true;
    }
    else
    {
        memcpy(pcm_ring + ((size_t)ring_head * PCM_RING_SLOT_BYTES),
               data,
               PCM_RING_SLOT_BYTES);
        ring_head = (ring_head + 1) % PCM_RING_SLOT_COUNT;
        ring_count++;
        notify_writer = true;
    }
    segment_unlock();

    if (notify_writer)
    {
        xTaskNotifyGive(writer_task_handle);
    }
    return ret;
}

esp_err_t audio_segment_recorder_stop(void)
{
    segment_lock();
    if (!recorder_active)
    {
        esp_err_t ret = writer_result;
        segment_unlock();
        return ret;
    }

    accepting = false;
    recorder_active = false;
    int64_t stop_time_us = esp_timer_get_time();
    if (session_start_time_us >= 0 && stop_time_us >= session_start_time_us)
    {
        recorder_stats.session_duration_ms =
            (uint64_t)(stop_time_us - session_start_time_us) / 1000ULL;
    }
    uint64_t stop_monotonic_ms =
        stop_time_us >= 0 ? (uint64_t)stop_time_us / 1000ULL : 0;
    char stop_run_id[sizeof(recorder_stats.run_id)];
    snprintf(stop_run_id, sizeof(stop_run_id), "%s", recorder_stats.run_id);
    uint64_t stop_session_duration_ms = recorder_stats.session_duration_ms;
    segment_unlock();

    ESP_LOGI(TAG,
             "session_event=stop_boundary event_monotonic_ms=%" PRIu64 " run_id=%s session_duration_ms=%" PRIu64,
             stop_monotonic_ms,
             stop_run_id,
             stop_session_duration_ms);

    xTaskNotifyGive(writer_task_handle);
    if (xSemaphoreTake(writer_stop_semaphore, portMAX_DELAY) != pdTRUE)
    {
        latch_writer_result(ESP_FAIL);
    }

    esp_err_t namespace_ret = refresh_namespace_cache();

    segment_lock();
    esp_err_t ret = writer_result;
    if (ret == ESP_OK && namespace_ret != ESP_OK)
    {
        ret = namespace_ret;
    }
    ui_session_stopped = true;
    session_start_time_us = -1;
    audio_segment_recorder_stats_t stats = recorder_stats;
    segment_unlock();

    ESP_LOGI(TAG,
             "session_event=stopped stop_monotonic_ms=%" PRIu64 " run_id=%s session_duration_ms=%" PRIu64 " started=%" PRIu32 " finalized=%" PRIu32 " enqueued=%" PRIu32 " uploaded=%" PRIu32 " retries=%" PRIu32 " local_gap_count=%" PRIu32 " storage_overflow_count=%" PRIu32,
             stop_monotonic_ms,
             stats.run_id,
             stats.session_duration_ms,
             stats.segments_started,
             stats.segments_finalized,
             stats.segments_enqueued,
             stats.segments_uploaded,
             stats.upload_retry_count,
             stats.local_gap_count,
             stats.storage_overflow_count);
    return ret;
}

void audio_segment_recorder_abort(void)
{
    (void)audio_segment_recorder_stop();
}

bool audio_segment_recorder_is_active(void)
{
    segment_lock();
    bool active = recorder_active && accepting && writer_result == ESP_OK;
    segment_unlock();
    return active;
}

bool audio_segment_recorder_upload_enabled(void)
{
    return runtime_config_audio_upload_enabled();
}

void audio_segment_recorder_get_stats(audio_segment_recorder_stats_t *stats)
{
    if (stats == NULL)
    {
        return;
    }

    segment_lock();
    *stats = recorder_stats;
    segment_unlock();
}

void audio_segment_recorder_get_ui_snapshot(audio_segment_recorder_ui_snapshot_t *snapshot)
{
    if (snapshot == NULL)
    {
        return;
    }

    memset(snapshot, 0, sizeof(*snapshot));
    if (!runtime_objects_are_ready())
    {
        return;
    }

    segment_lock();
    snapshot->initialized = ui_initialized;
    snapshot->active = recorder_active && accepting && writer_result == ESP_OK;
    snapshot->current_session_started = ui_current_session_started;
    snapshot->session_stopped = ui_session_stopped;
    snapshot->namespace_state_known = ui_namespace_state_known;
    snapshot->namespace_clear = ui_namespace_clear;
    snapshot->upload_error = ui_upload_error;
    if (ui_upload_target_segment_index > 0 &&
        strcmp(ui_upload_target_run_id, recorder_stats.run_id) == 0)
    {
        snapshot->upload_target_segment_index = ui_upload_target_segment_index;
    }
    snapshot->segments_finalized = recorder_stats.segments_finalized;
    snapshot->segments_uploaded = recorder_stats.segments_uploaded;
    snapshot->pending_segments = pending_segment_count_locked();
    snapshot->upload_error_segment_index = ui_upload_error_segment_index;
    snprintf(snapshot->run_id, sizeof(snapshot->run_id), "%s", recorder_stats.run_id);
    snprintf(snapshot->upload_error_run_id,
             sizeof(snapshot->upload_error_run_id),
             "%s",
             ui_upload_error_run_id);
    snapshot->session_complete = snapshot->current_session_started &&
                                 snapshot->session_stopped &&
                                 snapshot->pending_segments == 0 &&
                                 snapshot->namespace_state_known &&
                                 snapshot->namespace_clear &&
                                 !snapshot->active;
    segment_unlock();
}
