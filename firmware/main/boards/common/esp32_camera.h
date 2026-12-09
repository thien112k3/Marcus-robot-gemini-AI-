#pragma once
#include "sdkconfig.h"

#include <lvgl.h>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

#include "camera.h"
#include "esp_camera.h"
#include "jpg/image_to_jpeg.h"

struct JpegChunk {
    uint8_t* data;
    size_t len;
};

class Esp32Camera : public Camera {
private:
    std::mutex camera_mutex_;
    bool streaming_on_ = false;
    bool swap_bytes_enabled_ = true;  // Swap pixel byte order for RGB565, enabled by default
    std::string explain_url_;
    std::string explain_token_;
    std::thread encoder_thread_;
    camera_fb_t* current_fb_ = nullptr;
    uint8_t* encode_buf_ = nullptr;  // Buffer for JPEG encoding (with optional byte swap)
    size_t encode_buf_size_ = 0;
    uint16_t captured_width_ = 0;
    uint16_t captured_height_ = 0;
    pixformat_t captured_format_ = PIXFORMAT_RGB565;
    size_t captured_data_len_ = 0;
    std::function<void()> before_capture_cb_;
    std::string pending_vision_prompt_;
    int64_t pending_prompt_ts_ms_ = 0;
    int64_t last_capture_ts_ms_ = 0;
    bool reuse_fresh_capture_ = false;

public:
    Esp32Camera(const camera_config_t& config);
    ~Esp32Camera();

    virtual void SetExplainUrl(const std::string& url, const std::string& token) override;
    virtual bool Capture() override;
    bool GrabRgb565Frame(uint16_t* dst, int dst_w, int dst_h);
    void SetBeforeCaptureCallback(std::function<void()> cb);
    void SetPendingCaptureOverride(const std::string& prompt, bool reuse_fresh_capture);
    virtual bool SetHMirror(bool enabled) override;
    virtual bool SetVFlip(bool enabled) override;
    virtual bool SetSwapBytes(bool enabled) override;
    virtual std::expected<std::string, std::string> Explain(const std::string& question) override;
    std::expected<std::string, std::string> Explain(const std::string& question,
                                                    const std::string& url,
                                                    const std::string& token) override;
};
