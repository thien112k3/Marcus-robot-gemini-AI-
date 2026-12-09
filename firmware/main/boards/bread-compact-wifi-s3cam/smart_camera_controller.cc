#include "smart_camera_controller.h"

#include <esp_log.h>
#include <cJSON.h>
#include <algorithm>
#include <cstdio>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "esp32_camera.h"
#include "lcd_display.h"
#include "mcp_server.h"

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

void SmartCameraController::StartFocus(int work_minutes, int check_interval_minutes) {
    work_minutes = std::clamp(work_minutes, 1, 120);
    check_interval_minutes = std::clamp(check_interval_minutes, 1, 30);
    focus_interval_sec_ = check_interval_minutes * 60;
    focus_remaining_sec_ = work_minutes * 60;
    focus_next_check_sec_ = focus_interval_sec_;
    focus_active_ = true;

    if (display_ != nullptr && !viewfinder_active_.load()) {
        char buf[64];
        snprintf(buf, sizeof(buf), "Focus: %d phút (kt mỗi %d phút)", work_minutes, check_interval_minutes);
        display_->ShowNotification(buf, 3000);
    }
    ESP_LOGI(TAG, "Focus started: %d min, posture check every %d min", work_minutes, check_interval_minutes);
}

void SmartCameraController::StopFocus() {
    if (!focus_active_.exchange(false)) {
        return;
    }
    focus_remaining_sec_ = 0;
    focus_next_check_sec_ = 0;
    if (display_ != nullptr && !viewfinder_active_.load()) {
        display_->ShowNotification("Đã tắt chế độ Focus", 2500);
    }
    ESP_LOGI(TAG, "Focus stopped");
}

std::string SmartCameraController::GetFocusStatusJson() const {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "active", focus_active_.load());
    cJSON_AddNumberToObject(root, "remaining_minutes", focus_remaining_sec_ / 60);
    cJSON_AddNumberToObject(root, "remaining_seconds", focus_remaining_sec_);
    cJSON_AddNumberToObject(root, "check_interval_minutes", focus_interval_sec_ / 60);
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

    // 2. Pomodoro Focus & Posture Check
    if (!focus_active_.load()) {
        return;
    }

    if (focus_remaining_sec_ > 0) {
        focus_remaining_sec_--;
    }

    if (focus_remaining_sec_ <= 0) {
        focus_active_ = false;
        Application::GetInstance().Schedule([this]() {
            auto& app = Application::GetInstance();
            app.PlaySound(Lang::Sounds::OGG_POPUP);
            if (app.GetDeviceState() == kDeviceStateIdle) {
                CloseViewfinder();
                app.WakeWordInvoke("Hết giờ");
            } else if (display_ != nullptr) {
                display_->ShowNotification("Hết giờ Focus! Nghỉ giải lao nhé", 5000);
            }
        });
        return;
    }

    if (focus_next_check_sec_ > 0) {
        focus_next_check_sec_--;
    }

    if (focus_next_check_sec_ <= 0) {
        focus_next_check_sec_ = focus_interval_sec_;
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
                focus_next_check_sec_ = 15;
            }
        });
        return;
    }

    if ((focus_remaining_sec_ % 60) == 0 && !viewfinder_active_.load()) {
        int mins = focus_remaining_sec_ / 60;
        Application::GetInstance().Schedule([this, mins]() {
            if (focus_active_.load() && display_ != nullptr && !viewfinder_active_.load() &&
                Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
                char buf[48];
                snprintf(buf, sizeof(buf), "Focus: còn %d phút", mins);
                display_->ShowNotification(buf, 2500);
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
        "Start Pomodoro study/work focus mode with periodic camera posture and phone-distraction checks. "
        "Args: `work_minutes` (1-120, default 25) and `check_interval_minutes` (1-30, default 5).",
        PropertyList({
            Property("work_minutes", kPropertyTypeInteger, 25, 1, 120),
            Property("check_interval_minutes", kPropertyTypeInteger, 5, 1, 30),
        }),
        [this](const PropertyList& properties) -> ReturnValue {
            int work = properties["work_minutes"].value<int>();
            int interval = properties["check_interval_minutes"].value<int>();
            StartFocus(work, interval);
            return GetFocusStatusJson();
        });

    mcp.AddTool(
        "self.focus.stop",
        "Stop Pomodoro study/work focus mode and cancel periodic camera posture checks.",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            StopFocus();
            return true;
        });

    mcp.AddTool(
        "self.focus.status",
        "Get current Pomodoro focus mode status and remaining minutes.",
        PropertyList(),
        [this](const PropertyList& properties) -> ReturnValue {
            return GetFocusStatusJson();
        });
}
