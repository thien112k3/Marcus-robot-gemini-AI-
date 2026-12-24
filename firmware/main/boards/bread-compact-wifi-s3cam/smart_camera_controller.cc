#include "smart_camera_controller.h"

#include <esp_log.h>
#include <cJSON.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

#include "application.h"
#include "assets/lang_config.h"
#include "backlight.h"
#include "board.h"
#include "esp32_camera.h"
#include "lcd_display.h"
#include "mcp_server.h"
#include "settings.h"

#define TAG "SmartCamera"

SmartCameraController* SmartCameraController::s_instance_ = nullptr;

namespace {

constexpr const char* kFocusCheckPrompt =
    "Chế độ tập trung đang bật, hãy kiểm tra tư thế ngồi học của người trong ảnh: "
    "nếu đang cúi quá sát, gục ngủ, cầm điện thoại hoặc rời khỏi bàn thì nhắc nhở ngắn gọn vui vẻ bằng tiếng Việt; "
    "nếu đang ngồi học nghiêm túc thì khen một câu thật ngắn.";

}  // namespace

SmartCameraController::SmartCameraController(Esp32Camera* camera, LcdDisplay* display)
    : camera_(camera), display_(display) {
    s_instance_ = this;
    if (camera_ != nullptr) {
        camera_->SetBeforeCaptureCallback([this]() { CloseViewfinder(); });
    }

    esp_timer_create_args_t timer_args = {
        .callback = &SmartCameraController::TickTimerCallback,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "smart_cam_tick",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &tick_timer_));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_timer_, 1000000));
}

SmartCameraController::~SmartCameraController() {
    CloseViewfinder();
    pc_monitor_mode_ = false;
    if (pc_monitor_task_ != nullptr) {
        for (int i = 0; i < 40 && pc_monitor_task_ != nullptr; i++) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    RestoreNightDimming();
    if (camera_ != nullptr) {
        camera_->SetBeforeCaptureCallback(nullptr);
    }
    if (tick_timer_ != nullptr) {
        esp_timer_stop(tick_timer_);
        esp_timer_delete(tick_timer_);
        tick_timer_ = nullptr;
    }
    if (s_instance_ == this) {
        s_instance_ = nullptr;
    }
}

const char* SmartCameraController::ModeBanner(CameraMode mode) {
    switch (mode) {
        case CameraMode::kQuickScan:
            return "QUÉT ĐỒ VẬT";
        case CameraMode::kVocab:
            return "HỌC TỪ VỰNG EN";
        case CameraMode::kOcr:
            return "MẮT ĐỌC NHANH";
        case CameraMode::kNormal:
        default:
            return "CAM TRỰC TIẾP";
    }
}

const char* SmartCameraController::ModeHint(CameraMode mode) {
    if (mode == CameraMode::kOcr) {
        return "BOOT x1: Đọc/Dịch | Giữ: Đổi | x2: Đóng";
    }
    return "BOOT x1: Chụp AI | Giữ: Đổi mode | x2: Đóng";
}

const char* SmartCameraController::ModeVisionPrompt(CameraMode mode) {
    switch (mode) {
        case CameraMode::kQuickScan:
            return "Hãy gọi tên thật ngắn gọn các đồ vật chính trong ảnh bằng tiếng Việt.";
        case CameraMode::kVocab:
            return "Hãy nhận diện đồ vật chính trong ảnh, cho biết tên tiếng Anh, phiên âm dễ đọc và nghĩa tiếng Việt thật ngắn gọn để học từ vựng.";
        case CameraMode::kOcr:
            return "Hãy đọc chính xác chữ, công thức hoặc mã QR trong ảnh; nếu là tiếng nước ngoài hãy dịch sang tiếng Việt và giải thích thật ngắn gọn.";
        case CameraMode::kNormal:
        default:
            return "Hãy mô tả ngắn gọn đồ vật chính trong ảnh bằng tiếng Việt.";
    }
}

CameraMode SmartCameraController::ParseMode(const std::string& mode_str) {
    if (mode_str == "scan" || mode_str == "quick_scan") {
        return CameraMode::kQuickScan;
    }
    if (mode_str == "vocab" || mode_str == "english") {
        return CameraMode::kVocab;
    }
    if (mode_str == "ocr" || mode_str == "read" || mode_str == "translate") {
        return CameraMode::kOcr;
    }
    return CameraMode::kNormal;
}

bool SmartCameraController::OpenViewfinder(CameraMode mode) {
    if (camera_ == nullptr || display_ == nullptr) {
        return false;
    }
    if (!viewfinder_active_.load() && viewfinder_task_ != nullptr) {
        for (int i = 0; i < 50 && viewfinder_task_ != nullptr; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    mode_ = mode;
    if (!display_->StartLiveCameraView(ModeBanner(mode_), ModeHint(mode_))) {
        return false;
    }
    if (viewfinder_active_.exchange(true)) {
        display_->SetLiveCameraBanner(ModeBanner(mode_), ModeHint(mode_));
        return true;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(
        &SmartCameraController::ViewfinderTaskEntry,
        "cam_viewfinder",
        4096,
        this,
        2,
        &viewfinder_task_,
        1);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create viewfinder task");
        viewfinder_active_ = false;
        viewfinder_task_ = nullptr;
        display_->StopLiveCameraView();
        return false;
    }
    return true;
}

void SmartCameraController::CloseViewfinder() {
    bool was_active = viewfinder_active_.exchange(false);
    if (viewfinder_task_ != nullptr) {
        for (int i = 0; i < 30 && viewfinder_task_ != nullptr; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    if (was_active && display_ != nullptr) {
        display_->StopLiveCameraView();
    }
}

void SmartCameraController::ToggleViewfinder() {
    if (viewfinder_active_.load()) {
        auto_scan_interval_sec_ = 0;
        auto_scan_countdown_sec_ = 0;
        CloseViewfinder();
    } else {
        OpenViewfinder(mode_);
    }
}

void SmartCameraController::SetMode(CameraMode mode, int auto_interval_sec, bool open_viewfinder) {
    mode_ = mode;
    auto_scan_interval_sec_ = std::clamp(auto_interval_sec, 0, 60);
    if (auto_scan_interval_sec_ > 0 && auto_scan_interval_sec_ < 5) {
        auto_scan_interval_sec_ = 5;
    }
    auto_scan_countdown_sec_ = auto_scan_interval_sec_;

    if (open_viewfinder) {
        OpenViewfinder(mode_);
    } else if (viewfinder_active_.load() && display_ != nullptr) {
        display_->SetLiveCameraBanner(ModeBanner(mode_), ModeHint(mode_));
    }

    if (display_ != nullptr && !viewfinder_active_.load()) {
        display_->ShowNotification(ModeBanner(mode_), 2000);
    }
}

void SmartCameraController::CycleMode() {
    switch (mode_) {
        case CameraMode::kNormal:
            mode_ = CameraMode::kVocab;
            break;
        case CameraMode::kVocab:
            mode_ = CameraMode::kOcr;
            break;
        case CameraMode::kOcr:
            mode_ = CameraMode::kQuickScan;
            break;
        case CameraMode::kQuickScan:
        default:
            mode_ = CameraMode::kNormal;
            break;
    }
    if (display_ != nullptr) {
        if (viewfinder_active_.load()) {
            display_->SetLiveCameraBanner(ModeBanner(mode_), ModeHint(mode_));
        } else {
            display_->ShowNotification(ModeBanner(mode_), 2000);
        }
    }
}

void SmartCameraController::TriggerCaptureAndAnalyze() {
    CloseViewfinder();
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle) {
        if (display_ != nullptr) {
            display_->ShowNotification("Đang bận, thử lại sau", 1500);
        }
        return;
    }

    app.PlaySound(Lang::Sounds::OGG_POPUP);
    if (camera_ == nullptr || !camera_->Capture()) {
        if (display_ != nullptr) {
            display_->ShowNotification("Lỗi chụp ảnh camera", 2000);
        }
        return;
    }

    camera_->SetPendingCaptureOverride(ModeVisionPrompt(mode_), true);
    app.WakeWordInvoke("Chụp ảnh đi");
}

std::string SmartCameraController::FormatVietnameseDate(const struct tm* tm_now) {
    static const char* kDays[] = {"CN", "T2", "T3", "T4", "T5", "T6", "T7"};
    int wday = (tm_now->tm_wday >= 0 && tm_now->tm_wday <= 6) ? tm_now->tm_wday : 0;
    char buf[32];
    snprintf(buf, sizeof(buf), "%s, %02d/%02d", kDays[wday], tm_now->tm_mday, tm_now->tm_mon + 1);
    return buf;
}

bool SmartCameraController::ParseRemindTime(const std::string& raw, time_t now, time_t& out_epoch,
                                            std::string& out_label) {
    std::string s;
    for (char ch : raw) {
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            s.push_back(ch);
        }
    }
    if (s.empty()) {
        return false;
    }

    int hour = -1;
    int minute = 0;
    const char* p = s.c_str();
    char* end1 = nullptr;
    long h_val = std::strtol(p, &end1, 10);
    if (end1 == p || h_val < 0 || h_val > 23) {
        return false;
    }
    hour = static_cast<int>(h_val);
    if (*end1 == ':' || *end1 == 'h' || *end1 == 'H') {
        const char* p2 = end1 + 1;
        if (*p2 != '\0') {
            char* end2 = nullptr;
            long m_val = std::strtol(p2, &end2, 10);
            if (end2 == p2 || m_val < 0 || m_val > 59) {
                return false;
            }
            minute = static_cast<int>(m_val);
        }
    } else if (*end1 != '\0') {
        return false;
    }

    struct tm target {};
    localtime_r(&now, &target);
    target.tm_hour = hour;
    target.tm_min = minute;
    target.tm_sec = 0;
    time_t candidate = mktime(&target);
    if (candidate == static_cast<time_t>(-1)) {
        return false;
    }
    if (candidate <= now - 30) {
        candidate += 86400;
    }
    out_epoch = candidate;
    char lbl[16];
    snprintf(lbl, sizeof(lbl), "%02d:%02d", hour, minute);
    out_label = lbl;
    return true;
}

void SmartCameraController::ScheduleBoardRefresh(bool periodic_tick) {
    if (!periodic_tick) {
        board_refresh_force_.store(true);
    }
    if (board_refresh_pending_.exchange(true)) {
        return;
    }
    Application::GetInstance().Schedule([this]() {
        board_refresh_pending_.store(false);
        bool force = board_refresh_force_.exchange(false);
        RefreshBoardDisplay(!force);
    });
}

void SmartCameraController::RefreshBoardDisplay(bool non_blocking) {
    if (display_ == nullptr || viewfinder_active_.load()) {
        return;
    }

    FocusPhase phase = FocusPhase::kIdle;
    int total_sec = 0;
    int remaining_sec = 0;
    bool note_on = false;
    std::string note_copy;
    std::string remind_copy;
    bool clock_on = false;
    bool colon_on = true;
    bool clock_sleeping = false;
    bool pc_mon_on = false;
    LcdDisplay::PcMonitorStats pc_stats_copy;

    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        phase = focus_phase_;
        total_sec = focus_total_sec_;
        remaining_sec = focus_remaining_sec_;
        note_on = note_active_;
        note_copy = note_text_;
        remind_copy = note_remind_label_;
        clock_on = clock_mode_;
        colon_on = clock_colon_on_;
        clock_sleeping = clock_sleeping_;
        pc_mon_on = pc_monitor_mode_.load();
        pc_stats_copy = pc_stats_;
    }

    if (phase == FocusPhase::kFocus || phase == FocusPhase::kBreak) {
        bool is_break = (phase == FocusPhase::kBreak);
        int mins = remaining_sec / 60;
        int secs = remaining_sec % 60;
        char tbuf[16];
        snprintf(tbuf, sizeof(tbuf), "%02d:%02d", mins, secs);
        int progress = (total_sec > 0) ? ((total_sec - remaining_sec) * 1000) / total_sec : 1000;
        display_->ShowFocusBoard(tbuf, is_break, progress, non_blocking);
        return;
    }

    if (note_on && !note_copy.empty()) {
        std::string header = remind_copy.empty() ? "GHI CHÚ" : ("GHIM • " + remind_copy);
        display_->ShowNoteBoard(header.c_str(), note_copy.c_str());
        return;
    }

    if (pc_mon_on) {
        display_->ShowPcMonitorBoard(pc_stats_copy, non_blocking);
        return;
    }

    if (clock_on) {
        time_t now = time(nullptr);
        struct tm tm_now {};
        localtime_r(&now, &tm_now);
        if (tm_now.tm_year >= 2025 - 1900) {
            char tbuf[16];
            snprintf(tbuf, sizeof(tbuf), colon_on ? "%02d:%02d" : "%02d %02d",
                     tm_now.tm_hour, tm_now.tm_min);
            std::string dbuf = FormatVietnameseDate(&tm_now);
            display_->ShowClockBoard(tbuf, dbuf.c_str(), non_blocking, clock_sleeping);
        } else {
            display_->ShowClockBoard("--:--", "Đang đồng bộ", non_blocking, clock_sleeping);
        }
        return;
    }

    if (display_->IsBoardVisible()) {
        display_->HideBoard(true);
    }
}

void SmartCameraController::StartFocus(int work_minutes, int break_minutes, int check_interval_minutes) {
    work_minutes = std::clamp(work_minutes, 1, 120);
    break_minutes = std::clamp(break_minutes, 0, 60);
    check_interval_minutes = std::clamp(check_interval_minutes, 1, 30);

    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        clock_mode_ = false;
        clock_mode_elapsed_sec_ = 0;
        clock_sleeping_ = false;
        pc_monitor_mode_ = false;
        focus_interval_sec_ = check_interval_minutes * 60;
        focus_total_sec_ = work_minutes * 60;
        focus_remaining_sec_ = focus_total_sec_;
        break_minutes_ = break_minutes;
        celebrate_trigger_sent_ = false;
        celebrate_saw_speaking_ = false;
        celebrate_elapsed_sec_ = 0;
        celebrate_after_speech_sec_ = 0;
        focus_next_check_sec_ = focus_interval_sec_;
        focus_phase_ = FocusPhase::kFocus;
        focus_active_ = true;
    }

    RestoreNightDimming();
    ScheduleBoardRefresh(false);
    ESP_LOGI(TAG, "Focus started: %d min work, %d min break, check every %d min",
             work_minutes, break_minutes, check_interval_minutes);
}

void SmartCameraController::StopFocus() {
    bool was_active = false;
    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        was_active = focus_active_.exchange(false) || (focus_phase_ != FocusPhase::kIdle);
        focus_phase_ = FocusPhase::kIdle;
        focus_total_sec_ = 0;
        focus_remaining_sec_ = 0;
        celebrate_trigger_sent_ = false;
        celebrate_saw_speaking_ = false;
        celebrate_elapsed_sec_ = 0;
        celebrate_after_speech_sec_ = 0;
        focus_next_check_sec_ = 0;
    }
    if (!was_active) {
        return;
    }

    ScheduleBoardRefresh(false);
    ESP_LOGI(TAG, "Focus stopped");
}

void SmartCameraController::RestoreNightDimming() {
    bool should_restore = false;
    uint8_t restore_val = 80;
    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        if (clock_night_dimmed_) {
            clock_night_dimmed_ = false;
            restore_val = saved_brightness_;
            should_restore = true;
        }
    }
    if (should_restore) {
        if (auto* bl = Board::GetInstance().GetBacklight()) {
            bl->SetBrightness(restore_val, false);
        }
    }
}

void SmartCameraController::SetClockMode(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        clock_mode_ = enabled;
        clock_colon_on_ = true;
        clock_mode_elapsed_sec_ = 0;
        clock_sleeping_ = false;
        if (enabled) {
            pc_monitor_mode_ = false;
            if (focus_active_.load() || focus_phase_ != FocusPhase::kIdle) {
                focus_active_ = false;
                focus_phase_ = FocusPhase::kIdle;
                focus_total_sec_ = 0;
                focus_remaining_sec_ = 0;
                celebrate_trigger_sent_ = false;
                celebrate_saw_speaking_ = false;
                celebrate_elapsed_sec_ = 0;
                celebrate_after_speech_sec_ = 0;
                focus_next_check_sec_ = 0;
            }
        }
    }
    RestoreNightDimming();
    ScheduleBoardRefresh(false);
    ESP_LOGI(TAG, "Clock mode set to %s", enabled ? "ON" : "OFF");
}

bool SmartCameraController::IsClockMode() const {
    std::lock_guard<std::mutex> lock(board_mutex_);
    return clock_mode_;
}

std::string SmartCameraController::ResolvePcStatsUrl() const {
    auto extract_origin = [](std::string raw) -> std::string {
        if (raw.rfind("wss://", 0) == 0) {
            raw.replace(0, 6, "https://");
        } else if (raw.rfind("ws://", 0) == 0) {
            raw.replace(0, 5, "http://");
        }
        if (raw.rfind("http://", 0) != 0 && raw.rfind("https://", 0) != 0) {
            return "";
        }
        size_t scheme_end = raw.find("://");
        size_t slash = raw.find('/', scheme_end + 3);
        if (slash != std::string::npos) {
            raw = raw.substr(0, slash);
        }
        return raw;
    };

    Settings ws_settings("websocket", false);
    std::string origin = extract_origin(ws_settings.GetString("url"));
    if (origin.empty()) {
        Settings wifi_settings("wifi", false);
        origin = extract_origin(wifi_settings.GetString("ota_url"));
    }
#ifdef CONFIG_OTA_URL
    if (origin.empty()) {
        origin = extract_origin(CONFIG_OTA_URL);
    }
#endif
    if (origin.empty()) {
        return "";
    }
    return origin + "/api/pc-stats";
}

void SmartCameraController::SetPcMonitorMode(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        if (enabled) {
            clock_mode_ = false;
            clock_mode_elapsed_sec_ = 0;
            clock_sleeping_ = false;
            focus_active_ = false;
            focus_phase_ = FocusPhase::kIdle;
            focus_total_sec_ = 0;
            focus_remaining_sec_ = 0;
            celebrate_trigger_sent_ = false;
            celebrate_saw_speaking_ = false;
            celebrate_elapsed_sec_ = 0;
            celebrate_after_speech_sec_ = 0;
            focus_next_check_sec_ = 0;
            pc_stats_ = LcdDisplay::PcMonitorStats{};
            pc_monitor_mode_ = true;
        } else {
            pc_monitor_mode_ = false;
        }
    }
    RestoreNightDimming();

    if (enabled && pc_monitor_task_ == nullptr) {
        BaseType_t ok = xTaskCreatePinnedToCore(
            &SmartCameraController::PcMonitorTaskEntry,
            "pc_mon_poll",
            4096,
            this,
            1,
            &pc_monitor_task_,
            0);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "Failed to create pc_mon_poll task");
            pc_monitor_task_ = nullptr;
        }
    }

    ScheduleBoardRefresh(false);
    ESP_LOGI(TAG, "PC monitor mode set to %s", enabled ? "ON" : "OFF");
}

void SmartCameraController::PcMonitorTaskEntry(void* arg) {
    auto* self = static_cast<SmartCameraController*>(arg);
    self->PcMonitorLoop();
}

void SmartCameraController::PcMonitorLoop() {
    ESP_LOGI(TAG, "PC monitor polling started");
    int fail_count = 0;
    std::string url = ResolvePcStatsUrl();
    ESP_LOGI(TAG, "PC monitor URL: %s", url.c_str());

    while (pc_monitor_mode_.load()) {
        bool updated = false;
        if (url.empty()) {
            url = ResolvePcStatsUrl();
        }
        if (!url.empty()) {
            auto network = Board::GetInstance().GetNetwork();
            if (network != nullptr) {
                auto http = network->CreateHttp(2);
                if (http != nullptr) {
                    http->SetTimeout(3500);
                    if (http->Open("GET", url)) {
                        auto code = http->GetStatusCode();
                        if (code && *code == 200) {
                            std::string body = http->ReadAll();
                            cJSON* root = cJSON_Parse(body.c_str());
                            if (cJSON_IsObject(root)) {
                                LcdDisplay::PcMonitorStats s;
                                s.online = true;
                                auto get_int = [root](const char* key, int def = 0) {
                                    auto* item = cJSON_GetObjectItem(root, key);
                                    return cJSON_IsNumber(item) ? item->valueint : def;
                                };
                                auto get_str = [root](const char* key, const char* def) {
                                    auto* item = cJSON_GetObjectItem(root, key);
                                    return (cJSON_IsString(item) && item->valuestring)
                                               ? std::string(item->valuestring)
                                               : std::string(def);
                                };
                                s.cpu_pct = std::clamp(get_int("cpu_pct", 0), 0, 100);
                                s.ram_pct = std::clamp(get_int("ram_pct", 0), 0, 100);
                                s.disk_pct = std::clamp(get_int("disk_pct", 0), 0, 100);
                                s.metric4_pct = std::clamp(get_int("metric4_pct", 0), 0, 100);
                                auto* warn_item = cJSON_GetObjectItem(root, "metric4_warn");
                                s.metric4_warn = cJSON_IsBool(warn_item) && cJSON_IsTrue(warn_item);
                                s.metric4_label = get_str("metric4_label", "Temp");
                                s.metric4_val = get_str("metric4_val", "--");
                                s.net_down_text = get_str("net_down_text", "0 KB/s");
                                s.net_up_text = get_str("net_up_text", "0 KB/s");
                                cJSON_Delete(root);

                                {
                                    std::lock_guard<std::mutex> lock(board_mutex_);
                                    pc_stats_ = std::move(s);
                                }
                                fail_count = 0;
                                updated = true;
                            } else if (root != nullptr) {
                                cJSON_Delete(root);
                            }
                        }
                        http->Close();
                    }
                }
            }
        }

        if (updated) {
            if (pc_monitor_mode_.load()) {
                ScheduleBoardRefresh(true);
            }
        } else {
            fail_count++;
            if (fail_count >= 5) {
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lock(board_mutex_);
                    if (pc_stats_.online) {
                        pc_stats_.online = false;
                        changed = true;
                    }
                }
                if (changed && pc_monitor_mode_.load()) {
                    ScheduleBoardRefresh(true);
                }
            }
        }

        for (int i = 0; i < 25 && pc_monitor_mode_.load(); i++) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }

    ESP_LOGI(TAG, "PC monitor polling stopped");
    pc_monitor_task_ = nullptr;
    vTaskDelete(nullptr);
}

std::string SmartCameraController::SetNote(const std::string& text, const std::string& remind_at,
                                           int duration_minutes) {
    size_t start = text.find_first_not_of(" \t\r\n");
    size_t end = text.find_last_not_of(" \t\r\n");
    std::string trimmed = (start == std::string::npos) ? "" : text.substr(start, end - start + 1);
    if (trimmed.empty()) {
        ClearNote();
        return GetFocusStatusJson();
    }

    time_t now = time(nullptr);
    time_t expire_epoch = 0;
    std::string remind_label;
    if (!remind_at.empty() && now >= 1700000000) {
        ParseRemindTime(remind_at, now, expire_epoch, remind_label);
    } else if (duration_minutes > 0 && now >= 1700000000) {
        duration_minutes = std::clamp(duration_minutes, 1, 1440);
        expire_epoch = now + duration_minutes * 60;
        struct tm tm_exp {};
        localtime_r(&expire_epoch, &tm_exp);
        char lbl[16];
        snprintf(lbl, sizeof(lbl), "%02d:%02d", tm_exp.tm_hour, tm_exp.tm_min);
        remind_label = lbl;
    }

    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        note_active_ = true;
        note_text_ = trimmed;
        note_remind_label_ = remind_label;
        note_expire_epoch_ = expire_epoch;
    }

    ScheduleBoardRefresh(false);
    ESP_LOGI(TAG, "Pinned note: '%s' remind='%s'", trimmed.c_str(), remind_label.c_str());
    return GetFocusStatusJson();
}

void SmartCameraController::ClearNote() {
    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        note_active_ = false;
        note_text_.clear();
        note_remind_label_.clear();
        note_expire_epoch_ = 0;
    }
    ScheduleBoardRefresh(false);
    ESP_LOGI(TAG, "Pinned note cleared");
}

std::string SmartCameraController::GetFocusStatusJson() const {
    std::lock_guard<std::mutex> lock(board_mutex_);
    const char* phase_str = "idle";
    if (focus_phase_ == FocusPhase::kFocus) {
        phase_str = "focus";
    } else if (focus_phase_ == FocusPhase::kCelebrate) {
        phase_str = "celebrate";
    } else if (focus_phase_ == FocusPhase::kBreak) {
        phase_str = "break";
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "active", focus_active_.load());
    cJSON_AddStringToObject(root, "phase", phase_str);
    cJSON_AddNumberToObject(root, "total_seconds", focus_total_sec_);
    cJSON_AddNumberToObject(root, "remaining_minutes", focus_remaining_sec_ / 60);
    cJSON_AddNumberToObject(root, "remaining_seconds", focus_remaining_sec_);
    cJSON_AddNumberToObject(root, "break_minutes", break_minutes_);
    cJSON_AddNumberToObject(root, "check_interval_minutes", focus_interval_sec_ / 60);
    cJSON_AddBoolToObject(root, "clock_mode", clock_mode_);
    cJSON_AddBoolToObject(root, "clock_sleeping", clock_sleeping_);
    cJSON_AddBoolToObject(root, "pc_monitor_mode", pc_monitor_mode_.load());
    cJSON_AddBoolToObject(root, "note_active", note_active_);
    cJSON_AddStringToObject(root, "note_text", note_text_.c_str());
    cJSON_AddStringToObject(root, "note_remind_at", note_remind_label_.c_str());
    char* str = cJSON_PrintUnformatted(root);
    std::string result = str ? str : "{}";
    if (str) {
        cJSON_free(str);
    }
    cJSON_Delete(root);
    return result;
}

void SmartCameraController::ViewfinderTaskEntry(void* arg) {
    auto* self = static_cast<SmartCameraController*>(arg);
    self->ViewfinderLoop();
}

void SmartCameraController::ViewfinderLoop() {
    ESP_LOGI(TAG, "Live viewfinder started");
    int fail_count = 0;
    while (viewfinder_active_.load()) {
        if (display_ != nullptr && camera_ != nullptr) {
            bool got_frame = false;
            display_->UpdateLiveCameraFrame([this, &got_frame](uint16_t* dst, int w, int h) {
                got_frame = camera_->GrabRgb565Frame(dst, w, h);
                return got_frame;
            });
            if (got_frame) {
                fail_count = 0;
            } else {
                fail_count++;
                if ((fail_count % 20) == 1) {
                    ESP_LOGW(TAG, "Viewfinder frame grab skipped/failed (count=%d)", fail_count);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(70));
    }
    ESP_LOGI(TAG, "Live viewfinder stopped");
    viewfinder_task_ = nullptr;
    vTaskDelete(nullptr);
}

void SmartCameraController::TickTimerCallback(void* arg) {
    auto* self = static_cast<SmartCameraController*>(arg);
    self->OnOneSecondTick();
}

void SmartCameraController::OnOneSecondTick() {
    // 1. Periodic Auto-Scan Mode
    if (auto_scan_interval_sec_ > 0 && auto_scan_countdown_sec_ > 0) {
        auto_scan_countdown_sec_--;
        if (auto_scan_countdown_sec_ <= 0) {
            auto_scan_countdown_sec_ = auto_scan_interval_sec_;
            Application::GetInstance().Schedule([this]() {
                if (auto_scan_interval_sec_ == 0) {
                    return;
                }
                auto& app = Application::GetInstance();
                if (app.GetDeviceState() == kDeviceStateIdle && camera_ != nullptr) {
                    CloseViewfinder();
                    camera_->SetPendingCaptureOverride(ModeVisionPrompt(mode_), false);
                    app.WakeWordInvoke("Chụp ảnh đi");
                } else {
                    auto_scan_countdown_sec_ = 5;
                }
            });
        }
    }

    // 2. Sticky Note / Reminder Expiration Check
    std::string expired_note_text;
    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        if (note_active_ && note_expire_epoch_ > 0) {
            time_t now = time(nullptr);
            if (now >= 1700000000 && now >= note_expire_epoch_) {
                expired_note_text = note_text_;
                note_active_ = false;
                note_text_.clear();
                note_remind_label_.clear();
                note_expire_epoch_ = 0;
            }
        }
    }
    if (!expired_note_text.empty()) {
        std::string safe_note;
        safe_note.reserve(expired_note_text.size());
        for (char c : expired_note_text) {
            if (c == '"' || c == '\\' || c == '\n' || c == '\r') {
                safe_note.push_back(' ');
            } else {
                safe_note.push_back(c);
            }
        }
        Application::GetInstance().Schedule([this, expired_note_text, safe_note]() {
            RefreshBoardDisplay();
            auto& app = Application::GetInstance();
            app.PlaySound(Lang::Sounds::OGG_POPUP);
            auto st = app.GetDeviceState();
            if (st == kDeviceStateIdle || st == kDeviceStateNotifying ||
                st == kDeviceStateListening) {
                CloseViewfinder();
                app.TriggerServerEvent("Nhắc hẹn: " + safe_note);
            } else if (display_ != nullptr) {
                display_->ShowNotification("Nhắc hẹn: " + expired_note_text, 5000);
            }
        });
    }

    // 3. Pomodoro Focus, Celebration, Break & Large Clock Signboard Tick
    bool should_refresh_board = false;
    bool force_refresh_board = false;
    bool want_night_dim = false;
    bool want_night_restore = false;
    bool focus_just_finished = false;
    bool trigger_celebrate_now = false;
    bool send_celebrate_trigger = false;
    bool celebrate_return_normal = false;
    bool break_just_finished = false;
    bool run_posture_check = false;
    int finished_break_minutes = 0;

    {
        std::lock_guard<std::mutex> lock(board_mutex_);
        if (focus_phase_ == FocusPhase::kFocus) {
            if (focus_remaining_sec_ > 0) {
                focus_remaining_sec_--;
            }
            if (focus_remaining_sec_ <= 0) {
                focus_just_finished = true;
                focus_phase_ = FocusPhase::kCelebrate;
                focus_active_ = (break_minutes_ > 0);
                celebrate_saw_speaking_ = false;
                celebrate_elapsed_sec_ = 0;
                celebrate_after_speech_sec_ = 0;
                finished_break_minutes = break_minutes_;
                auto dev_state = Application::GetInstance().GetDeviceState();
                if (dev_state != kDeviceStateSpeaking) {
                    celebrate_trigger_sent_ = true;
                    trigger_celebrate_now = true;
                } else {
                    celebrate_trigger_sent_ = false;
                }
            } else {
                should_refresh_board = true;
                if (focus_next_check_sec_ > 0) {
                    focus_next_check_sec_--;
                }
                if (focus_next_check_sec_ <= 0) {
                    focus_next_check_sec_ = focus_interval_sec_;
                    run_posture_check = true;
                }
            }
        } else if (focus_phase_ == FocusPhase::kCelebrate) {
            auto dev_state = Application::GetInstance().GetDeviceState();
            celebrate_elapsed_sec_++;
            bool celebrate_finished = false;

            if (!celebrate_trigger_sent_) {
                if (dev_state != kDeviceStateSpeaking || celebrate_elapsed_sec_ >= 5) {
                    celebrate_trigger_sent_ = true;
                    send_celebrate_trigger = true;
                    celebrate_elapsed_sec_ = 0;
                    finished_break_minutes = break_minutes_;
                }
            } else {
                if (dev_state == kDeviceStateSpeaking) {
                    celebrate_saw_speaking_ = true;
                    celebrate_after_speech_sec_ = 0;
                    if (celebrate_elapsed_sec_ >= 45) {
                        celebrate_finished = true;
                    }
                } else if (celebrate_saw_speaking_) {
                    celebrate_after_speech_sec_++;
                    if (celebrate_after_speech_sec_ >= 1) {
                        celebrate_finished = true;
                    }
                } else if (celebrate_elapsed_sec_ >= 12) {
                    celebrate_finished = true;
                }
            }

            if (celebrate_finished) {
                if (break_minutes_ > 0) {
                    focus_phase_ = FocusPhase::kBreak;
                    focus_active_ = true;
                    focus_total_sec_ = break_minutes_ * 60;
                    focus_remaining_sec_ = focus_total_sec_;
                    should_refresh_board = true;
                    force_refresh_board = true;
                } else {
                    focus_phase_ = FocusPhase::kIdle;
                    focus_active_ = false;
                    celebrate_return_normal = true;
                }
            }
        } else if (focus_phase_ == FocusPhase::kBreak) {
            if (focus_remaining_sec_ > 0) {
                focus_remaining_sec_--;
            }
            if (focus_remaining_sec_ <= 0) {
                focus_phase_ = FocusPhase::kIdle;
                focus_active_ = false;
                break_just_finished = true;
            } else {
                should_refresh_board = true;
            }
        } else if (clock_mode_ && !note_active_ && !pc_monitor_mode_.load()) {
            clock_colon_on_ = !clock_colon_on_;
            should_refresh_board = true;

            time_t now = time(nullptr);
            struct tm tm_now {};
            localtime_r(&now, &tm_now);
            bool time_valid = (tm_now.tm_year >= 2025 - 1900);
            bool in_sleep_hours =
                time_valid && (tm_now.tm_hour == 12 || tm_now.tm_hour >= 19 || tm_now.tm_hour < 6);
            bool is_night = time_valid && (tm_now.tm_hour >= 19 || tm_now.tm_hour < 6);

            auto dev_state = Application::GetInstance().GetDeviceState();
            if (dev_state == kDeviceStateSpeaking) {
                clock_mode_elapsed_sec_ = 0;
            } else if (clock_mode_elapsed_sec_ < 3600) {
                clock_mode_elapsed_sec_++;
            }

            bool want_sleep = in_sleep_hours && (clock_mode_elapsed_sec_ >= 300);
            if (want_sleep != clock_sleeping_) {
                clock_sleeping_ = want_sleep;
                force_refresh_board = true;
                if (want_sleep && is_night) {
                    want_night_dim = true;
                } else if (!want_sleep) {
                    want_night_restore = true;
                }
            }
        }
    }

    if (want_night_dim) {
        Application::GetInstance().Schedule([this]() {
            auto* bl = Board::GetInstance().GetBacklight();
            if (bl == nullptr) {
                return;
            }
            bool do_dim = false;
            {
                std::lock_guard<std::mutex> lock(board_mutex_);
                if (clock_sleeping_ && !clock_night_dimmed_) {
                    saved_brightness_ = std::max<uint8_t>(bl->brightness(), 40);
                    clock_night_dimmed_ = true;
                    do_dim = true;
                }
            }
            if (do_dim) {
                bl->SetBrightness(35, false);
                ESP_LOGI(TAG, "Clock sleep night dimming ON (saved=%u%% -> 35%%)", saved_brightness_);
            }
        });
    } else if (want_night_restore) {
        Application::GetInstance().Schedule([this]() { RestoreNightDimming(); });
    }

    if (focus_just_finished) {
        Application::GetInstance().Schedule([this, trigger_celebrate_now, finished_break_minutes]() {
            if (display_ != nullptr) {
                display_->HideBoard(false);
            }
            CloseViewfinder();
            auto& app = Application::GetInstance();
            app.SetActiveEmotion("happy", false);
            app.PlaySound(Lang::Sounds::OGG_POPUP);
            if (trigger_celebrate_now) {
                app.TriggerServerEvent("Hết giờ|break=" + std::to_string(finished_break_minutes));
            }
        });
        return;
    }

    if (send_celebrate_trigger) {
        Application::GetInstance().Schedule([finished_break_minutes]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateSpeaking) {
                app.AbortSpeaking(kAbortReasonNone);
            }
            app.SetActiveEmotion("happy", false);
            app.TriggerServerEvent("Hết giờ|break=" + std::to_string(finished_break_minutes));
        });
        return;
    }

    if (celebrate_return_normal) {
        Application::GetInstance().Schedule([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() != kDeviceStateSpeaking) {
                app.SetActiveEmotion("neutral", false);
            }
            RefreshBoardDisplay();
        });
        return;
    }

    if (break_just_finished) {
        Application::GetInstance().Schedule([this]() {
            auto& app = Application::GetInstance();
            if (display_ != nullptr) {
                display_->HideBoard(true);
                display_->ShowNotification("Hết giờ nghỉ giải lao!", 4000);
            }
            app.SetActiveEmotion("neutral", false);
            app.PlaySound(Lang::Sounds::OGG_POPUP);
            if (app.GetDeviceState() == kDeviceStateListening) {
                app.TriggerServerEvent("Hết giờ nghỉ");
            }
            RefreshBoardDisplay();
        });
        return;
    }

    if (should_refresh_board && !viewfinder_active_.load()) {
        ScheduleBoardRefresh(!force_refresh_board);
    }

    if (run_posture_check) {
        Application::GetInstance().Schedule([this]() {
            if (!focus_active_.load()) {
                return;
            }
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateIdle && camera_ != nullptr) {
                CloseViewfinder();
                camera_->SetPendingCaptureOverride(kFocusCheckPrompt, false);
                app.WakeWordInvoke("Chụp ảnh đi");
            } else {
                std::lock_guard<std::mutex> lock(board_mutex_);
                focus_next_check_sec_ = 15;
            }
        });
    }
}

void SmartCameraController::InitializeTools() {
    auto& mcp = McpServer::GetInstance();

    mcp.AddTool(
        "self.camera.open_viewfinder",
        "Open the live camera viewfinder on the 240x240 screen so the user can aim at objects, text, or QR codes. "
        "Optional `mode`: `normal`, `scan`, `vocab`, or `ocr`.",
        PropertyList({Property("mode", kPropertyTypeString, std::string("normal"))}),
        [this](const PropertyList& properties) -> ReturnValue {
            auto mode = ParseMode(properties["mode"].value<std::string>());
            bool ok = OpenViewfinder(mode);
            return ok;
        });

    mcp.AddTool(
        "self.camera.close_viewfinder",
        "Close the live camera viewfinder on the screen and stop any periodic auto-scan.",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            auto_scan_interval_sec_ = 0;
            auto_scan_countdown_sec_ = 0;
            CloseViewfinder();
            return true;
        });

    mcp.AddTool(
        "self.camera.set_mode",
        "Switch camera recognition mode: `normal` (general object recognition), `scan` (fast object naming), "
        "`vocab` (English vocabulary learning with word, pronunciation, and Vietnamese meaning), or `ocr` (read/translate text or QR). "
        "Set `auto_interval_sec` (0 to disable, or 5-60 seconds) for hands-free periodic scanning, and `open_viewfinder` (true/false) to show live camera.",
        PropertyList({
            Property("mode", kPropertyTypeString, std::string("vocab")),
            Property("auto_interval_sec", kPropertyTypeInteger, 0, 0, 60),
            Property("open_viewfinder", kPropertyTypeBoolean, true),
        }),
        [this](const PropertyList& properties) -> ReturnValue {
            auto mode = ParseMode(properties["mode"].value<std::string>());
            int interval = properties["auto_interval_sec"].value<int>();
            bool open_vf = properties["open_viewfinder"].value<bool>();
            SetMode(mode, interval, open_vf);
            return std::string("Mode set to ") + ModeBanner(mode);
        });

    mcp.AddTool(
        "self.camera.read_and_translate",
        "Take a photo with the camera and read text, formulas, medicine labels, or QR codes, or translate foreign text into Vietnamese. "
        "Use this when the user asks to read, translate, explain text/homework, or scan a QR code. "
        "Args: `task`: `translate`, `read`, `explain`, or `qr`.",
        PropertyList({Property("task", kPropertyTypeString, std::string("translate"))}),
        [](const PropertyList& properties, const McpRequestContext& context) -> ToolResult {
            auto camera = Board::GetInstance().GetCamera();
            if (camera == nullptr) {
                return std::unexpected("Camera unavailable");
            }
            if (s_instance_ != nullptr) {
                s_instance_->CloseViewfinder();
            }

            TaskPriorityReset priority_reset(1);
            if (!camera->Capture()) {
                return std::unexpected("Failed to capture photo");
            }

            auto task = properties["task"].value<std::string>();
            std::string prompt;
            if (task == "read") {
                prompt = "Hãy đọc nguyên văn rõ ràng phần chữ hoặc số có trong ảnh. Nếu mờ hoặc thiếu chữ hãy nói rõ phần nào chưa đọc được.";
            } else if (task == "explain") {
                prompt = "Hãy đọc nội dung, công thức hoặc bài tập trong ảnh rồi giải thích từng bước thật dễ hiểu bằng tiếng Việt.";
            } else if (task == "qr") {
                prompt = "Hãy kiểm tra xem trong ảnh có mã QR hoặc mã vạch không; nếu có hãy đọc nội dung/đường link và mô tả ngắn gọn bằng tiếng Việt.";
            } else {
                prompt = "Hãy trích xuất phần chữ trong ảnh (sách, nhãn thuốc, hướng dẫn...) và dịch tự nhiên sang tiếng Việt; nếu có lưu ý quan trọng hãy tóm tắt ngắn gọn.";
            }

            auto result = context.vision ? camera->Explain(prompt, context.vision->url, context.vision->token)
                                         : camera->Explain(prompt);
            if (!result) {
                return std::unexpected(std::move(result.error()));
            }
            return std::move(*result);
        });

    mcp.AddTool(
        "self.focus.start",
        "Start Pomodoro study/work focus mode showing a large countdown board on screen with periodic posture checks, "
        "optionally followed by a break countdown. "
        "Args: `work_minutes` (1-120, default 25), `break_minutes` (0-60, default 5; pass 0 to return to normal right after congratulation instead of starting a break), and `check_interval_minutes` (1-30, default 5).",
        PropertyList({
            Property("work_minutes", kPropertyTypeInteger, 25, 1, 120),
            Property("break_minutes", kPropertyTypeInteger, 5, 0, 60),
            Property("check_interval_minutes", kPropertyTypeInteger, 5, 1, 30),
        }),
        [this](const PropertyList& properties) -> ReturnValue {
            int work = properties["work_minutes"].value<int>();
            int brk = properties["break_minutes"].value<int>();
            int interval = properties["check_interval_minutes"].value<int>();
            StartFocus(work, brk, interval);
            return GetFocusStatusJson();
        });

    mcp.AddTool(
        "self.focus.stop",
        "Stop Pomodoro study/work focus or break mode and cancel posture checks.",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            StopFocus();
            return GetFocusStatusJson();
        });

    mcp.AddTool(
        "self.focus.status",
        "Get current Pomodoro focus mode, large clock mode, and pinned sticky note status.",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            return GetFocusStatusJson();
        });

    mcp.AddTool(
        "self.screen.set_clock_mode",
        "Show or hide the large Chibi clock signboard (HH:MM and date). "
        "Call when the user asks to open/show or close/turn off the clock.",
        PropertyList({Property("enabled", kPropertyTypeBoolean, true)}),
        [this](const PropertyList& properties) -> ReturnValue {
            bool enabled = properties["enabled"].value<bool>();
            SetClockMode(enabled);
            return GetFocusStatusJson();
        });

    mcp.AddTool(
        "self.screen.set_pc_monitor",
        "Show or hide the wireless PC/laptop hardware monitor signboard (CPU, RAM, Disk, Temp/Battery, Network speed). "
        "Call when the user asks to monitor or check PC/laptop stats or turn off PC monitor.",
        PropertyList({Property("enabled", kPropertyTypeBoolean, true)}),
        [this](const PropertyList& properties) -> ReturnValue {
            bool enabled = properties["enabled"].value<bool>();
            SetPcMonitorMode(enabled);
            return GetFocusStatusJson();
        });

    mcp.AddTool(
        "self.screen.set_note",
        "Pin a short sticky note or timed reminder on the Chibi signboard until the user clears it or the reminder time arrives. "
        "Args: `text` (short note, e.g. 'Hop luc 15h' or 'Uong nuoc'), optional `remind_at` ('HH:MM' 24h format), optional `duration_minutes` (relative minutes until reminder).",
        PropertyList({
            Property("text", kPropertyTypeString),
            Property("remind_at", kPropertyTypeString, std::string("")),
            Property("duration_minutes", kPropertyTypeInteger, 0, 0, 1440),
        }),
        [this](const PropertyList& properties) -> ReturnValue {
            auto text = properties["text"].value<std::string>();
            auto remind_at = properties["remind_at"].value<std::string>();
            int dur = properties["duration_minutes"].value<int>();
            return SetNote(text, remind_at, dur);
        });

    mcp.AddTool(
        "self.screen.clear_note",
        "Clear the pinned sticky note or reminder from the Chibi signboard.",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            ClearNote();
            return GetFocusStatusJson();
        });
}
