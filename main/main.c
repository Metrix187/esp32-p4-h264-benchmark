/*
 * ESP32-P4X-EYE v3.1 — Hardware H.264 encoder benchmark.
 *
 * Pipeline:
 *   OV2710  ──MIPI-CSI──>  ESP-Video (V4L2 mmap)  ──>  HW H.264 encoder
 *
 * Every 5 seconds we print:
 *   - Capture FPS   (frames DQBUF'd from the CSI driver)
 *   - Encode  FPS   (frames the H.264 encoder consumed and emitted NALUs for)
 *   - Encode latency min / max / avg (ms, single-frame)
 *   - Output bitrate (kbit/s) — sum of NALU bytes over the window
 */

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FAILED
#define MAP_FAILED ((void *)-1)
#endif

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"

/* esp_video / V4L2 */
#include "esp_cam_sensor_xclk.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "linux/videodev2.h"

/* esp_h264 single-stream hardware encoder */
#include "esp_h264_alloc.h"
#include "esp_h264_enc_single.h"
#include "esp_h264_enc_single_hw.h"

static const char *TAG = "h264_bench";

/* ───── Board pins (taken from working synesthetic-glitch-cam main.c) ───── */
#define CAM_SCCB_I2C_PORT 1
#define CAM_SCCB_SCL      GPIO_NUM_13
#define CAM_SCCB_SDA      GPIO_NUM_14
#define CAM_SCCB_FREQ_HZ  400000
#define CAM_RST_PIN       GPIO_NUM_26
#define CAM_EN_PIN        GPIO_NUM_12          /* camera module power */
#define CAM_XCLK_PIN      GPIO_NUM_11
#define CAM_XCLK_FREQ_HZ  24000000

/* ───── Benchmark configuration ──────────────────────────────────────────── */
#define BENCH_WIDTH   1920
#define BENCH_HEIGHT  1080
#define BENCH_FPS     25                  /* OV2710 RAW10 max */
#define BENCH_BITRATE (4 * 1024 * 1024)   /* 4 Mbit/s target */
#define BENCH_GOP     25
#define CAM_BUF_COUNT 3
#define REPORT_PERIOD_US (5 * 1000 * 1000ULL)

#define BENCH_V4L2_FMT V4L2_PIX_FMT_YUV420
#define BENCH_H264_FMT ESP_H264_RAW_FMT_O_UYY_E_VYY

/* ───── State ────────────────────────────────────────────────────────────── */
static int      s_video_fd = -1;
static void    *s_cam_mmap[CAM_BUF_COUNT];
static size_t   s_cam_buf_len;
static uint32_t s_cam_w, s_cam_h;

static esp_h264_enc_handle_t s_enc;
static esp_cam_sensor_xclk_handle_t s_xclk_handle;

static uint32_t s_capture_count;
static uint32_t s_encode_count;
static uint64_t s_bytes_out;
static uint64_t s_lat_sum_us;
static uint64_t s_lat_min_us = UINT64_MAX;
static uint64_t s_lat_max_us;

/* ───── Camera bring-up via esp_video / V4L2 ─────────────────────────────── */
static esp_err_t camera_init(void)
{
    /* 1. XCLK — sensor needs a 24 MHz clock before it will respond to SCCB. */
    esp_cam_sensor_xclk_config_t xclk_cfg = {
        .esp_clock_router_cfg = {
            .xclk_pin     = CAM_XCLK_PIN,
            .xclk_freq_hz = CAM_XCLK_FREQ_HZ,
        },
    };
    esp_err_t ret = esp_cam_sensor_xclk_allocate(ESP_CAM_SENSOR_XCLK_ESP_CLOCK_ROUTER,
                                                 &s_xclk_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "xclk alloc: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = esp_cam_sensor_xclk_start(s_xclk_handle, &xclk_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "xclk start: %s", esp_err_to_name(ret));
        return ret;
    }

    /* 2. EN pin (camera module power) via RTC GPIO, held high. */
    rtc_gpio_init(CAM_EN_PIN);
    rtc_gpio_set_direction(CAM_EN_PIN, RTC_GPIO_MODE_OUTPUT_ONLY);
    rtc_gpio_pulldown_dis(CAM_EN_PIN);
    rtc_gpio_pullup_dis(CAM_EN_PIN);
    rtc_gpio_hold_dis(CAM_EN_PIN);
    rtc_gpio_set_level(CAM_EN_PIN, 1);
    rtc_gpio_hold_en(CAM_EN_PIN);
    vTaskDelay(pdMS_TO_TICKS(5));

    /* 3. Hardware reset pulse on RST. */
    gpio_config_t rst_io = {
        .pin_bit_mask = BIT64(CAM_RST_PIN),
        .mode         = GPIO_MODE_OUTPUT,
    };
    gpio_config(&rst_io);
    gpio_set_level(CAM_RST_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(CAM_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(20));

    /* 4. Bring up esp_video (which probes OV2710 over SCCB). */
    esp_video_init_csi_config_t csi_cfg = {
        .sccb_config = {
            .init_sccb = true,
            .i2c_config = {
                .port    = CAM_SCCB_I2C_PORT,
                .scl_pin = CAM_SCCB_SCL,
                .sda_pin = CAM_SCCB_SDA,
            },
            .freq = CAM_SCCB_FREQ_HZ,
        },
        .reset_pin = -1,  /* already pulsed above */
        .pwdn_pin  = -1,
    };
    esp_video_init_config_t vid_init_cfg = { .csi = &csi_cfg };
    esp_err_t err = esp_video_init(&vid_init_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_video_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (s_video_fd < 0) {
        ESP_LOGE(TAG, "open(%s) failed: %d", ESP_VIDEO_MIPI_CSI_DEVICE_NAME, errno);
        return ESP_FAIL;
    }

    struct v4l2_format fmt = {0};
    fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width       = BENCH_WIDTH;
    fmt.fmt.pix.height      = BENCH_HEIGHT;
    fmt.fmt.pix.pixelformat = BENCH_V4L2_FMT;
    if (ioctl(s_video_fd, VIDIOC_S_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_S_FMT failed: %d", errno);
        return ESP_FAIL;
    }

    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_video_fd, VIDIOC_G_FMT, &fmt) != 0) {
        ESP_LOGE(TAG, "VIDIOC_G_FMT failed: %d", errno);
        return ESP_FAIL;
    }
    s_cam_w = fmt.fmt.pix.width;
    s_cam_h = fmt.fmt.pix.height;
    ESP_LOGI(TAG, "ISP negotiated %" PRIu32 "x%" PRIu32 " fmt=0x%08" PRIx32
                  " bytesperline=%" PRIu32 " sizeimage=%" PRIu32,
             s_cam_w, s_cam_h, (uint32_t)fmt.fmt.pix.pixelformat,
             (uint32_t)fmt.fmt.pix.bytesperline, (uint32_t)fmt.fmt.pix.sizeimage);

    if (fmt.fmt.pix.pixelformat != BENCH_V4L2_FMT) {
        ESP_LOGE(TAG, "ISP refused YUV420 — got 0x%08" PRIx32, (uint32_t)fmt.fmt.pix.pixelformat);
        return ESP_FAIL;
    }

    struct v4l2_requestbuffers req = {0};
    req.count  = CAM_BUF_COUNT;
    req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_video_fd, VIDIOC_REQBUFS, &req) != 0) {
        ESP_LOGE(TAG, "VIDIOC_REQBUFS failed: %d", errno);
        return ESP_FAIL;
    }

    for (uint32_t i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = {0};
        buf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index  = i;
        if (ioctl(s_video_fd, VIDIOC_QUERYBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QUERYBUF[%" PRIu32 "] failed", i);
            return ESP_FAIL;
        }
        s_cam_buf_len = buf.length;
        s_cam_mmap[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE,
                             MAP_SHARED, s_video_fd, buf.m.offset);
        if (s_cam_mmap[i] == MAP_FAILED) {
            ESP_LOGE(TAG, "mmap[%" PRIu32 "] failed", i);
            return ESP_FAIL;
        }
        if (ioctl(s_video_fd, VIDIOC_QBUF, &buf) != 0) {
            ESP_LOGE(TAG, "VIDIOC_QBUF[%" PRIu32 "] failed", i);
            return ESP_FAIL;
        }
    }

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(s_video_fd, VIDIOC_STREAMON, &type) != 0) {
        ESP_LOGE(TAG, "VIDIOC_STREAMON failed: %d", errno);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "camera streaming, %d buffers of %u bytes each",
             CAM_BUF_COUNT, (unsigned)s_cam_buf_len);
    return ESP_OK;
}

/* ───── Hardware H.264 encoder bring-up ──────────────────────────────────── */
static esp_err_t encoder_init(void)
{
    esp_h264_enc_cfg_hw_t cfg = {
        .gop      = BENCH_GOP,
        .fps      = BENCH_FPS,
        .res      = { .width = BENCH_WIDTH, .height = BENCH_HEIGHT },
        .rc       = { .bitrate = BENCH_BITRATE, .qp_min = 26, .qp_max = 40 },
        .pic_type = BENCH_H264_FMT,
    };

    esp_h264_err_t err = esp_h264_enc_hw_new(&cfg, &s_enc);
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "esp_h264_enc_hw_new failed: %d", (int)err);
        return ESP_FAIL;
    }
    err = esp_h264_enc_open(s_enc);
    if (err != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "esp_h264_enc_open failed: %d", (int)err);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "HW H.264 encoder ready: %dx%d @ %d fps, target %d kbit/s",
             BENCH_WIDTH, BENCH_HEIGHT, BENCH_FPS, BENCH_BITRATE / 1024);
    return ESP_OK;
}

/* ───── Reporting ────────────────────────────────────────────────────────── */
static void report_and_reset(uint64_t window_us)
{
    double secs = window_us / 1e6;
    double cap_fps = s_capture_count / secs;
    double enc_fps = s_encode_count  / secs;
    double bitrate_kbps = (s_bytes_out * 8.0) / (secs * 1000.0);

    double lat_min_ms = (s_lat_min_us == UINT64_MAX) ? 0.0 : s_lat_min_us / 1000.0;
    double lat_max_ms = s_lat_max_us / 1000.0;
    double lat_avg_ms = s_encode_count
        ? (s_lat_sum_us / (double)s_encode_count) / 1000.0
        : 0.0;

    printf("\n──── H.264 benchmark (%.1fs window) ────\n", secs);
    printf("  resolution        : %" PRIu32 "x%" PRIu32 "\n", s_cam_w, s_cam_h);
    printf("  capture  FPS      : %6.2f  (%" PRIu32 " frames)\n", cap_fps, s_capture_count);
    printf("  encode   FPS      : %6.2f  (%" PRIu32 " frames)\n", enc_fps, s_encode_count);
    printf("  encode   latency  : min=%.2f  avg=%.2f  max=%.2f  ms\n",
           lat_min_ms, lat_avg_ms, lat_max_ms);
    printf("  output   bitrate  : %.1f kbit/s  (%llu bytes)\n",
           bitrate_kbps, (unsigned long long)s_bytes_out);
    printf("  free  PSRAM       : %u KB\n",
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    printf("  free  INTERNAL    : %u KB\n",
           (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    printf("─────────────────────────────────────────\n");
    fflush(stdout);

    s_capture_count = 0;
    s_encode_count  = 0;
    s_bytes_out     = 0;
    s_lat_sum_us    = 0;
    s_lat_min_us    = UINT64_MAX;
    s_lat_max_us    = 0;
}

/* ───── Benchmark task ───────────────────────────────────────────────────── */
static void bench_task(void *arg)
{
    (void)arg;

    const size_t out_cap = 256 * 1024;
    uint32_t out_actual = 0;
    uint8_t *out_buf = esp_h264_aligned_calloc(16, 1, out_cap, &out_actual, MALLOC_CAP_SPIRAM);
    if (!out_buf) {
        ESP_LOGE(TAG, "out_buf alloc failed");
        vTaskDelete(NULL);
        return;
    }

    uint64_t window_start = esp_timer_get_time();

    for (;;) {
        struct v4l2_buffer vbuf = {0};
        vbuf.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        vbuf.memory = V4L2_MEMORY_MMAP;
        if (ioctl(s_video_fd, VIDIOC_DQBUF, &vbuf) != 0) {
            ESP_LOGW(TAG, "DQBUF failed: %d", errno);
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        s_capture_count++;

        esp_h264_enc_in_frame_t in = {
            .raw_data = {
                .buffer = s_cam_mmap[vbuf.index],
                .len    = vbuf.bytesused ? vbuf.bytesused : s_cam_buf_len,
            },
            .pts = (uint32_t)(esp_timer_get_time() / 1000),
        };
        esp_h264_enc_out_frame_t out = {
            .raw_data = { .buffer = out_buf, .len = out_cap },
        };

        uint64_t t0 = esp_timer_get_time();
        esp_h264_err_t er = esp_h264_enc_process(s_enc, &in, &out);
        uint64_t t1 = esp_timer_get_time();

        ioctl(s_video_fd, VIDIOC_QBUF, &vbuf);

        if (er == ESP_H264_ERR_OK && out.length > 0) {
            uint64_t dt = t1 - t0;
            s_encode_count++;
            s_bytes_out  += out.length;
            s_lat_sum_us += dt;
            if (dt < s_lat_min_us) s_lat_min_us = dt;
            if (dt > s_lat_max_us) s_lat_max_us = dt;
        } else if (er != ESP_H264_ERR_OK) {
            ESP_LOGW(TAG, "enc_process err=%d", (int)er);
        }

        uint64_t now = esp_timer_get_time();
        if (now - window_start >= REPORT_PERIOD_US) {
            report_and_reset(now - window_start);
            window_start = now;
        }
    }
}

/* ───── app_main ─────────────────────────────────────────────────────────── */
void app_main(void)
{
    /* Let USB-Serial/JTAG host re-enumerate after firmware boot. */
    vTaskDelay(pdMS_TO_TICKS(2000));

    ESP_LOGI(TAG, "ESP32-P4 H.264 hardware encoder benchmark");
    ESP_LOGI(TAG, "PSRAM total: %u MB",
             (unsigned)(esp_psram_get_size() / (1024 * 1024)));

    if (camera_init() != ESP_OK) {
        ESP_LOGE(TAG, "camera_init failed — halting");
        return;
    }
    if (encoder_init() != ESP_OK) {
        ESP_LOGE(TAG, "encoder_init failed — halting");
        return;
    }

    xTaskCreatePinnedToCore(bench_task, "h264_bench", 8192, NULL, 5, NULL, 1);
}
