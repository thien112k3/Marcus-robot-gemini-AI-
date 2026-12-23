#include "lvgl_gif.h"
#include <esp_log.h>
#include <cstring>

#define TAG "LvglGif"

LvglGif::LvglGif(const lv_img_dsc_t* img_dsc)
    : gif_(nullptr), timer_(nullptr), last_call_(0), playing_(false), loaded_(false),
      loop_delay_ms_(0), loop_waiting_(false), loop_wait_start_(0) {
    if (!img_dsc || !img_dsc->data) {
        ESP_LOGE(TAG, "Invalid image descriptor");
        return;
    }

    gif_ = gd_open_gif_data(img_dsc->data);
    if (!gif_) {
        ESP_LOGE(TAG, "Failed to open GIF from image descriptor");
        return;
    }

    // Setup LVGL image descriptor
    memset(&img_dsc_, 0, sizeof(img_dsc_));
    img_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    img_dsc_.header.flags = LV_IMAGE_FLAGS_MODIFIABLE;
    img_dsc_.header.cf = LV_COLOR_FORMAT_ARGB8888;
    img_dsc_.header.w = gif_->width;
    img_dsc_.header.h = gif_->height;
    img_dsc_.header.stride = gif_->width * 4;
    img_dsc_.data = gif_->canvas;
    img_dsc_.data_size = gif_->width * gif_->height * 4;

    // Render first frame
    if (gif_->canvas) {
        gd_render_frame(gif_, gif_->canvas);
    }

    loaded_ = true;
    ESP_LOGD(TAG, "GIF loaded from image descriptor: %dx%d", gif_->width, gif_->height);
}

// Destructor
LvglGif::~LvglGif() {
    Cleanup();
}

// LvglImage interface implementation
const lv_img_dsc_t* LvglGif::image_dsc() const {
    if (!loaded_) {
        return nullptr;
    }
    return &img_dsc_;
}

// Animation control methods
void LvglGif::Start() {
    if (!loaded_ || !gif_) {
        ESP_LOGW(TAG, "GIF not loaded, cannot start");
        return;
    }

    if (!timer_) {
        timer_ = lv_timer_create([](lv_timer_t* timer) {
            LvglGif* gif_obj = static_cast<LvglGif*>(lv_timer_get_user_data(timer));
            gif_obj->NextFrame();
        }, 10, this);
    }

    if (timer_) {
        playing_ = true;
        loop_waiting_ = false;  // Reset loop waiting state
        last_call_ = lv_tick_get() - 1000;
        lv_timer_resume(timer_);
        lv_timer_reset(timer_);
        lv_timer_ready(timer_);

        ESP_LOGD(TAG, "GIF animation started");
    }
}

void LvglGif::Pause() {
    if (timer_) {
        playing_ = false;
        lv_timer_pause(timer_);
        ESP_LOGD(TAG, "GIF animation paused");
    }
}

void LvglGif::Resume() {
    if (!loaded_ || !gif_) {
        ESP_LOGW(TAG, "GIF not loaded, cannot resume");
        return;
    }

    if (!timer_) {
        Start();
        return;
    }

    playing_ = true;
    last_call_ = lv_tick_get();
    lv_timer_resume(timer_);
    ESP_LOGD(TAG, "GIF animation resumed");
}

void LvglGif::Stop(bool rewind_render) {
    if (timer_) {
        playing_ = false;
        lv_timer_pause(timer_);
    }

    // Reset loop waiting state
    loop_waiting_ = false;
    has_prev_rect_ = false;
    dirty_x_ = 0;
    dirty_y_ = 0;
    dirty_w_ = gif_ ? static_cast<int32_t>(gif_->width) : 0;
    dirty_h_ = gif_ ? static_cast<int32_t>(gif_->height) : 0;

    if (gif_ && rewind_render) {
        int32_t saved_loop = gif_->loop_count;
        gd_rewind(gif_);
        if (saved_loop > 0) {
            gif_->loop_count = saved_loop;
        }
        // Render first frame without advancing
        if (gif_->canvas) {
            gd_render_frame(gif_, gif_->canvas);
        }
        ESP_LOGD(TAG, "GIF animation stopped and rewound");
    }
}

bool LvglGif::IsPlaying() const {
    return playing_;
}

bool LvglGif::IsLoaded() const {
    return loaded_;
}

int32_t LvglGif::GetLoopCount() const {
    if (!loaded_ || !gif_) {
        return -1;
    }
    return gif_->loop_count;
}

void LvglGif::SetLoopCount(int32_t count) {
    if (!loaded_ || !gif_) {
        ESP_LOGW(TAG, "GIF not loaded, cannot set loop count");
        return;
    }
    gif_->loop_count = count;
}

uint32_t LvglGif::GetLoopDelay() const {
    return loop_delay_ms_;
}

void LvglGif::SetLoopDelay(uint32_t delay_ms) {
    loop_delay_ms_ = delay_ms;
    ESP_LOGD(TAG, "Loop delay set to %lu ms", delay_ms);
}

uint16_t LvglGif::width() const {
    if (!loaded_ || !gif_) {
        return 0;
    }
    return gif_->width;
}

uint16_t LvglGif::height() const {
    if (!loaded_ || !gif_) {
        return 0;
    }
    return gif_->height;
}

void LvglGif::SetFrameCallback(std::function<void()> callback) {
    frame_callback_ = callback;
}

void LvglGif::SetCompleteCallback(std::function<void()> callback) {
    complete_callback_ = std::move(callback);
}

void LvglGif::GetLastFrameArea(int32_t& x, int32_t& y, int32_t& w, int32_t& h) const {
    if (!loaded_ || !gif_ || dirty_w_ <= 0 || dirty_h_ <= 0) {
        x = 0;
        y = 0;
        w = gif_ ? static_cast<int32_t>(gif_->width) : 0;
        h = gif_ ? static_cast<int32_t>(gif_->height) : 0;
        return;
    }
    x = dirty_x_;
    y = dirty_y_;
    w = dirty_w_;
    h = dirty_h_;
}

void LvglGif::NextFrame() {
    if (!loaded_ || !gif_ || !playing_) {
        return;
    }

    // Check if we're in loop wait state (only for infinite loop GIFs with delay)
    if (loop_waiting_) {
        uint32_t wait_elapsed = lv_tick_elaps(loop_wait_start_);
        if (wait_elapsed < loop_delay_ms_) {
            // Still waiting for loop delay
            return;
        }
        // Loop delay completed, continue playing
        loop_waiting_ = false;
        ESP_LOGD(TAG, "Loop delay completed, continuing GIF");
    }

    // Check if enough time has passed for the next frame
    uint32_t elapsed = lv_tick_elaps(last_call_);
    if (elapsed < gif_->gce.delay * 10) {
        return;
    }

    last_call_ = lv_tick_get();

    // Save previous frame sub-rect and file position before advancing
    if (gif_->fw > 0 && gif_->fh > 0) {
        prev_fx_ = gif_->fx;
        prev_fy_ = gif_->fy;
        prev_fw_ = gif_->fw;
        prev_fh_ = gif_->fh;
        has_prev_rect_ = true;
    }
    uint32_t pos_before = gif_->f_rw_p;

    // Get next frame
    int has_next = gd_get_frame(gif_);
    if (has_next == 0) {
        // Animation truly finished (non-infinite loop)
        playing_ = false;
        if (timer_) {
            lv_timer_pause(timer_);
        }
        ESP_LOGD(TAG, "GIF animation completed");
        auto cb = complete_callback_;
        if (cb) {
            cb();
        }
        return;
    }

    // Detect loop by checking if file position jumped back (rewound to start)
    // This works for looping GIFs regardless of when loop_count is set
    if (loop_delay_ms_ > 0 && gif_->f_rw_p < pos_before) {
        // File position decreased, meaning GIF looped back to beginning
        // Start waiting before rendering this frame
        has_prev_rect_ = false;
        loop_waiting_ = true;
        loop_wait_start_ = lv_tick_get();
        ESP_LOGD(TAG, "GIF completed one cycle, waiting %lu ms before next loop", loop_delay_ms_);
        return;
    }

    // Compute union dirty rect covering both disposal of previous frame and new frame
    if (gif_->fw > 0 && gif_->fh > 0) {
        int32_t x1 = gif_->fx;
        int32_t y1 = gif_->fy;
        int32_t x2 = static_cast<int32_t>(gif_->fx) + static_cast<int32_t>(gif_->fw);
        int32_t y2 = static_cast<int32_t>(gif_->fy) + static_cast<int32_t>(gif_->fh);
        if (has_prev_rect_) {
            if (prev_fx_ < x1) x1 = prev_fx_;
            if (prev_fy_ < y1) y1 = prev_fy_;
            int32_t px2 = static_cast<int32_t>(prev_fx_) + static_cast<int32_t>(prev_fw_);
            int32_t py2 = static_cast<int32_t>(prev_fy_) + static_cast<int32_t>(prev_fh_);
            if (px2 > x2) x2 = px2;
            if (py2 > y2) y2 = py2;
        }
        if (x1 < 0) x1 = 0;
        if (y1 < 0) y1 = 0;
        if (x2 > gif_->width) x2 = gif_->width;
        if (y2 > gif_->height) y2 = gif_->height;
        dirty_x_ = x1;
        dirty_y_ = y1;
        dirty_w_ = x2 - x1;
        dirty_h_ = y2 - y1;
    } else {
        dirty_x_ = 0;
        dirty_y_ = 0;
        dirty_w_ = gif_->width;
        dirty_h_ = gif_->height;
    }

    // Render current frame
    if (gif_->canvas) {
        gd_render_frame(gif_, gif_->canvas);
        
        // Call frame callback if set
        if (frame_callback_) {
            frame_callback_();
        }
    }
}

void LvglGif::Cleanup() {
    // Stop and delete timer
    if (timer_) {
        lv_timer_delete(timer_);
        timer_ = nullptr;
    }

    // Close GIF decoder
    if (gif_) {
        gd_close_gif(gif_);
        gif_ = nullptr;
    }

    playing_ = false;
    loaded_ = false;
    
    // Clear image descriptor
    memset(&img_dsc_, 0, sizeof(img_dsc_));
}
