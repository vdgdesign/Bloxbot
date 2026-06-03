#include "wifi_board.h"
#include "codecs/es8311_audio_codec.h"
#include "display/lcd_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "i2c_device.h"
#include "assets/lang_config.h"
#include "events_storage.h"
#include "mcp_server.h"
#include "press_to_talk_mcp_tool.h"
#include "settings.h"
#include "system_info.h"

#include <cJSON.h>
#include <esp_log.h>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_gc9a01.h>

#define TAG "AtomS3R+EchoBase"

#define PI4IOE_ADDR          0x43
#define PI4IOE_REG_CTRL      0x00
#define PI4IOE_REG_IO_PP     0x07
#define PI4IOE_REG_IO_DIR    0x03
#define PI4IOE_REG_IO_OUT    0x05
#define PI4IOE_REG_IO_PULLUP 0x0D

namespace {
constexpr const char* kCalendarWebhookKey = "calendar_url";

/** Final response must be 200 after any Google-hosted redirects (see PostEventToWebhook). */
bool IsCalendarWebhookHttpSuccess(int status) {
    return status == 200;
}

bool IsGoogleAppsScriptPostRedirectUrl(const std::string& u) {
    static const char* kPrefixes[] = {
        "https://script.google.com/",
        "https://script.googleusercontent.com/",
    };
    for (const char* p : kPrefixes) {
        size_t len = std::strlen(p);
        if (u.size() >= len && u.compare(0, len, p) == 0) {
            return true;
        }
    }
    return false;
}

time_t DayStart(time_t base, int day_offset) {
    struct tm tm_now = {};
    localtime_r(&base, &tm_now);
    tm_now.tm_hour = 0;
    tm_now.tm_min = 0;
    tm_now.tm_sec = 0;
    tm_now.tm_mday += day_offset;
    return mktime(&tm_now);
}

time_t MonthStart(time_t base, int month_offset) {
    struct tm tm_now = {};
    localtime_r(&base, &tm_now);
    tm_now.tm_mday = 1;
    tm_now.tm_hour = 0;
    tm_now.tm_min = 0;
    tm_now.tm_sec = 0;
    tm_now.tm_mon += month_offset;
    return mktime(&tm_now);
}

bool ParseDateLocal(const std::string& date, time_t& out_day_start) {
    int year = 0;
    int month = 0;
    int day = 0;
    if (std::sscanf(date.c_str(), "%d-%d-%d", &year, &month, &day) != 3) {
        if (std::sscanf(date.c_str(), "%d-%d", &month, &day) != 2) {
            return false;
        }
        time_t now = time(nullptr);
        struct tm tm_now = {};
        localtime_r(&now, &tm_now);
        year = tm_now.tm_year + 1900;
    }
    struct tm tm_day = {};
    tm_day.tm_year = year - 1900;
    tm_day.tm_mon = month - 1;
    tm_day.tm_mday = day;
    tm_day.tm_hour = 0;
    tm_day.tm_min = 0;
    tm_day.tm_sec = 0;
    tm_day.tm_isdst = -1;
    out_day_start = mktime(&tm_day);
    return out_day_start != static_cast<time_t>(-1);
}

bool ParseTimeLocal(const std::string& time_value, int& out_hour, int& out_min, int& out_sec) {
    std::string s;
    s.reserve(time_value.size());
    for (char c : time_value) {
        if (c != ' ' && c != '\t') {
            s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    if (s.empty()) {
        return false;
    }
    bool is_pm = false;
    bool is_am = false;
    if (s.size() >= 2 && s.compare(s.size() - 2, 2, "pm") == 0) {
        is_pm = true;
        s.resize(s.size() - 2);
    } else if (s.size() >= 2 && s.compare(s.size() - 2, 2, "am") == 0) {
        is_am = true;
        s.resize(s.size() - 2);
    }

    int hour = 0;
    int min = 0;
    int sec = 0;
    if (std::sscanf(s.c_str(), "%d:%d:%d", &hour, &min, &sec) == 3) {
        // 24h or 12h with seconds
    } else if (std::sscanf(s.c_str(), "%d:%d", &hour, &min) == 2) {
        sec = 0;
    } else if ((is_am || is_pm) && std::sscanf(s.c_str(), "%d", &hour) == 1) {
        min = 0;
        sec = 0;
    } else {
        return false;
    }

    if (is_am || is_pm) {
        if (hour < 1 || hour > 12 || min < 0 || min > 59 || sec < 0 || sec > 59) {
            return false;
        }
        if (is_am) {
            if (hour == 12) {
                hour = 0;
            }
        } else {
            if (hour != 12) {
                hour += 12;
            }
        }
    } else {
        if (hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 59) {
            return false;
        }
    }

    out_hour = hour;
    out_min = min;
    out_sec = sec;
    return true;
}

bool BuildLocalTimestamp(const std::string& date, const std::string& time_value,
                         time_t& out_timestamp, std::string& error) {
    time_t day_start = 0;
    if (date.empty()) {
        error = "Missing date; provide date or timestamp";
        return false;
    }
    if (!ParseDateLocal(date, day_start)) {
        error = "Invalid date; use YYYY-MM-DD or MM-DD";
        return false;
    }
    struct tm tm_local = {};
    localtime_r(&day_start, &tm_local);
    if (!time_value.empty()) {
        int hour = 0;
        int min = 0;
        int sec = 0;
        if (!ParseTimeLocal(time_value, hour, min, sec)) {
            error = "Invalid time; use HH:MM, HH:MM:SS, or 12-hour like 2:00pm";
            return false;
        }
        tm_local.tm_hour = hour;
        tm_local.tm_min = min;
        tm_local.tm_sec = sec;
    }
    tm_local.tm_isdst = -1;
    out_timestamp = mktime(&tm_local);
    if (out_timestamp == static_cast<time_t>(-1)) {
        error = "Failed to build timestamp";
        return false;
    }
    return true;
}

bool ResolveRange(const std::string& range, const std::string& date, int start_param, int end_param,
                  time_t& out_start, time_t& out_end, std::string& error) {
    time_t now = time(nullptr);
    if (range == "next_week") {
        out_start = now;
        out_end = now + 7 * 24 * 60 * 60;
        return true;
    }
    if (range == "next_month") {
        time_t start_next = MonthStart(now, 1);
        time_t start_after = MonthStart(now, 2);
        out_start = start_next;
        out_end = start_after - 1;
        return true;
    }
    if (range == "last_month") {
        time_t start_last = MonthStart(now, -1);
        time_t start_current = MonthStart(now, 0);
        out_start = start_last;
        out_end = start_current - 1;
        return true;
    }
    if (range == "today") {
        out_start = DayStart(now, 0);
        out_end = out_start + 24 * 60 * 60 - 1;
        return true;
    }
    if (range == "tomorrow") {
        out_start = DayStart(now, 1);
        out_end = out_start + 24 * 60 * 60 - 1;
        return true;
    }
    if (range == "day_after_tomorrow") {
        out_start = DayStart(now, 2);
        out_end = out_start + 24 * 60 * 60 - 1;
        return true;
    }
    if (range == "yesterday") {
        out_start = DayStart(now, -1);
        out_end = out_start + 24 * 60 * 60 - 1;
        return true;
    }
    if (range == "on_date") {
        time_t day_start = 0;
        if (!ParseDateLocal(date, day_start)) {
            error = "Invalid date; use YYYY-MM-DD for on_date";
            return false;
        }
        out_start = day_start;
        out_end = day_start + 24 * 60 * 60 - 1;
        return true;
    }
    if (range == "custom") {
        if (start_param <= 0 || end_param <= 0 || start_param > end_param) {
            error = "Invalid custom range; use unix seconds for start/end";
            return false;
        }
        out_start = static_cast<time_t>(start_param);
        out_end = static_cast<time_t>(end_param);
        return true;
    }
    error = "Unsupported range; use next_week, next_month, last_month, today, tomorrow, "
            "day_after_tomorrow, yesterday, on_date, or custom";
    return false;
}

struct EventsSyncContext {
    EventsStorage* storage = nullptr;
    std::string url;
    std::string device_id;
    bool* in_progress = nullptr;
    bool user_initiated = false;
};

bool PostEventToWebhook(const std::string& url, const std::string& device_id,
                        const EventsStorage::EventPayload& payload, std::string& error) {
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    http->SetHeader("Content-Type", "application/json");
    http->SetTimeout(10000);

    Settings time_settings("time", false);
    int offset_min = time_settings.GetInt("tz_off_min", 0);
    time_t adjusted_ts = payload.timestamp;
    if (offset_min != 0) {
        adjusted_ts -= static_cast<time_t>(offset_min) * 60;
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    cJSON_AddStringToObject(root.get(), "device_id", device_id.c_str());
    cJSON_AddStringToObject(root.get(), "title", payload.title.c_str());
    cJSON_AddNumberToObject(root.get(), "timestamp", static_cast<double>(adjusted_ts));
    cJSON_AddStringToObject(root.get(), "type", payload.type.c_str());
    cJSON_AddStringToObject(root.get(), "notes", payload.notes.c_str());

    std::unique_ptr<char, decltype(&free)> out(cJSON_PrintUnformatted(root.get()), free);
    if (!out) {
        error = "Failed to serialize payload";
        return false;
    }

    const std::string body(out.get());
    std::string current_url = url;
    std::string method = "POST";
    constexpr int kMaxAttempts = 8;

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (method == "POST") {
            http->SetHeader("Content-Type", "application/json");
            http->SetContent(std::string(body));
        }
        http->SetTimeout(10000);

        if (!http->Open(method, current_url)) {
            error = "HTTP open failed: " + std::to_string(http->GetLastError());
            return false;
        }

        int status = http->GetStatusCode();

        if (IsCalendarWebhookHttpSuccess(status)) {
            std::string resp = http->ReadAll();
            http->Close();
            ESP_LOGI(TAG, "Calendar webhook HTTP %d (attempt=%d) for '%s': %s",
                     status, attempt, payload.title.c_str(), resp.c_str());

            std::unique_ptr<cJSON, decltype(&cJSON_Delete)> jr(cJSON_Parse(resp.c_str()), cJSON_Delete);
            if (jr) {
                cJSON* ok_item = cJSON_GetObjectItem(jr.get(), "ok");
                if (cJSON_IsBool(ok_item) && !cJSON_IsTrue(ok_item)) {
                    cJSON* err_item = cJSON_GetObjectItem(jr.get(), "error");
                    error = "Apps Script error: ";
                    error += cJSON_IsString(err_item) ? err_item->valuestring : "unknown";
                    ESP_LOGW(TAG, "Calendar script returned ok=false: %s", error.c_str());
                    return false;
                }
            }
            return true;
        }

        if (status != 301 && status != 302 && status != 303 && status != 307 && status != 308) {
            http->Close();
            error = "HTTP " + std::to_string(status) +
                    " (check Web app: Execute as Me, Who has access: Anyone)";
            return false;
        }

        std::string loc = http->GetResponseHeader("Location");
        http->Close();

        if (loc.empty()) {
            error = "HTTP " + std::to_string(status) + " redirect without Location header";
            return false;
        }
        if (loc[0] == '/') {
            loc = "https://script.google.com" + loc;
        }
        if (!IsGoogleAppsScriptPostRedirectUrl(loc)) {
            error = "redirect to disallowed URL (expected script.google.com or script.googleusercontent.com)";
            return false;
        }

        ESP_LOGI(TAG, "Calendar webhook redirect %d -> %s", status, loc.c_str());

        if (status == 301 || status == 302 || status == 303) {
            method = "GET";
        }

        if (attempt + 1 >= kMaxAttempts) {
            error = "too many redirects posting to calendar web app";
            return false;
        }
        current_url = std::move(loc);
    }

    error = "too many redirects posting to calendar web app";
    return false;
}

void EventsSyncTask(void* arg) {
    auto* ctx = static_cast<EventsSyncContext*>(arg);
    EventsStorage::SyncResult result = ctx->storage->SyncUnsyncedEvents(
        [ctx](const EventsStorage::EventPayload& payload, std::string& error) -> bool {
            ESP_LOGI(TAG, "Syncing event '%s'", payload.title.c_str());
            bool ok = PostEventToWebhook(ctx->url, ctx->device_id, payload, error);
            if (!ok) {
                ESP_LOGW(TAG, "Sync failed for '%s': %s", payload.title.c_str(), error.c_str());
            } else {
                ESP_LOGI(TAG, "Sync OK for '%s'", payload.title.c_str());
            }
            return ok;
        });
    ESP_LOGI(TAG, "Sync complete: attempted=%d synced=%d failed=%d",
             result.attempted, result.synced, static_cast<int>(result.failed_titles.size()));
    if (ctx->user_initiated) {
        std::string message = "Synced " + std::to_string(result.synced) + " events.";
        if (!result.failed_titles.empty()) {
            message += " Some failed.";
        }
        Application::GetInstance().EnqueueSpeechRequest(message);
    }
    if (ctx->in_progress) {
        *ctx->in_progress = false;
    }
    delete ctx;
    vTaskDelete(nullptr);
}

} // namespace

class Pi4ioe : public I2cDevice {
public:
    Pi4ioe(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : I2cDevice(i2c_bus, addr) {
        WriteReg(PI4IOE_REG_IO_PP, 0x00); // Set to high-impedance
        WriteReg(PI4IOE_REG_IO_PULLUP, 0xFF); // Enable pull-up
        WriteReg(PI4IOE_REG_IO_DIR, 0x6E); // Set input=0, output=1
        WriteReg(PI4IOE_REG_IO_OUT, 0xFF); // Set outputs to 1
    }

    void SetSpeakerMute(bool mute) {
        WriteReg(PI4IOE_REG_IO_OUT, mute ? 0x00 : 0xFF);
    }
};

class Lp5562 : public I2cDevice {
public:
    Lp5562(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : I2cDevice(i2c_bus, addr) {
        WriteReg(0x00, 0B01000000); // Set chip_en to 1
        WriteReg(0x08, 0B00000001); // Enable internal clock
        WriteReg(0x70, 0B00000000); // Configure all LED outputs to be controlled from I2C registers

        // PWM clock frequency 558 Hz
        auto data = ReadReg(0x08);
        data = data | 0B01000000;
        WriteReg(0x08, data);
    }

    void SetBrightness(uint8_t brightness) {
        // Map 0~100 to 0~255
        brightness = brightness * 255 / 100;
        WriteReg(0x0E, brightness);
    }
};

class CustomBacklight : public Backlight {
public:
    CustomBacklight(Lp5562* lp5562) : lp5562_(lp5562) {}

    void SetBrightnessImpl(uint8_t brightness) override {
        if (lp5562_) {
            lp5562_->SetBrightness(brightness);
        } else {
            ESP_LOGE(TAG, "LP5562 not available");
        }
    }

private:
    Lp5562* lp5562_ = nullptr;
};

static const gc9a01_lcd_init_cmd_t gc9107_lcd_init_cmds[] = {
    //  {cmd, { data }, data_size, delay_ms}
    {0xfe, (uint8_t[]){0x00}, 0, 0},
    {0xef, (uint8_t[]){0x00}, 0, 0},
    {0xb0, (uint8_t[]){0xc0}, 1, 0},
    {0xb2, (uint8_t[]){0x2f}, 1, 0},
    {0xb3, (uint8_t[]){0x03}, 1, 0},
    {0xb6, (uint8_t[]){0x19}, 1, 0},
    {0xb7, (uint8_t[]){0x01}, 1, 0},
    {0xac, (uint8_t[]){0xcb}, 1, 0},
    {0xab, (uint8_t[]){0x0e}, 1, 0},
    {0xb4, (uint8_t[]){0x04}, 1, 0},
    {0xa8, (uint8_t[]){0x19}, 1, 0},
    {0xb8, (uint8_t[]){0x08}, 1, 0},
    {0xe8, (uint8_t[]){0x24}, 1, 0},
    {0xe9, (uint8_t[]){0x48}, 1, 0},
    {0xea, (uint8_t[]){0x22}, 1, 0},
    {0xc6, (uint8_t[]){0x30}, 1, 0},
    {0xc7, (uint8_t[]){0x18}, 1, 0},
    {0xf0,
    (uint8_t[]){0x1f, 0x28, 0x04, 0x3e, 0x2a, 0x2e, 0x20, 0x00, 0x0c, 0x06,
                0x00, 0x1c, 0x1f, 0x0f},
    14, 0},
    {0xf1,
    (uint8_t[]){0x00, 0x2d, 0x2f, 0x3c, 0x6f, 0x1c, 0x0b, 0x00, 0x00, 0x00,
                0x07, 0x0d, 0x11, 0x0f},
    14, 0},
};

class AtomS3rEchoBaseBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    i2c_master_bus_handle_t i2c_bus_internal_;
    Pi4ioe* pi4ioe_ = nullptr;
    Lp5562* lp5562_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    bool is_echo_base_connected_ = false;
    PressToTalkMcpTool* press_to_talk_tool_ = nullptr;
    EventsStorage events_storage_;
    bool events_sync_in_progress_ = false;

    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
        
        i2c_bus_cfg.i2c_port = I2C_NUM_0;
        i2c_bus_cfg.sda_io_num = GPIO_NUM_45;
        i2c_bus_cfg.scl_io_num = GPIO_NUM_0;
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_internal_));
    }

    void I2cDetect() {
        is_echo_base_connected_ = false;
        uint8_t echo_base_connected_flag = 0x00;
        uint8_t address;
        printf("     0  1  2  3  4  5  6  7  8  9  a  b  c  d  e  f\r\n");
        for (int i = 0; i < 128; i += 16) {
            printf("%02x: ", i);
            for (int j = 0; j < 16; j++) {
                fflush(stdout);
                address = i + j;
                esp_err_t ret = i2c_master_probe(i2c_bus_, address, pdMS_TO_TICKS(200));
                if (ret == ESP_OK) {
                    printf("%02x ", address);
                    if (address == 0x18) {
                        echo_base_connected_flag |= 0xF0;
                    } else if (address == 0x43) {
                        echo_base_connected_flag |= 0x0F;
                    }
                } else if (ret == ESP_ERR_TIMEOUT) {
                    printf("UU ");
                } else {
                    printf("-- ");
                }
            }
            printf("\r\n");
        }
        is_echo_base_connected_ = (echo_base_connected_flag == 0xFF);
    }

    void CheckEchoBaseConnection() {
        if (is_echo_base_connected_) {
            return;
        }
        
        // Pop error page
        InitializeLp5562();
        InitializeSpi();
        InitializeGc9107Display();
        InitializeButtons();
        GetBacklight()->SetBrightness(100);
        display_->SetStatus(Lang::Strings::ERROR);
        display_->SetEmotion("triangle_exclamation");
        display_->SetChatMessage("system", "Echo Base\nnot connected");
        
        while (1) {
            ESP_LOGE(TAG, "Atomic Echo Base is disconnected");
            vTaskDelay(pdMS_TO_TICKS(1000));

            // Rerun detection
            I2cDetect();
            if (is_echo_base_connected_) {
                vTaskDelay(pdMS_TO_TICKS(500));
                I2cDetect();
                if (is_echo_base_connected_) {
                    ESP_LOGI(TAG, "Atomic Echo Base is reconnected");
                    vTaskDelay(pdMS_TO_TICKS(200));
                    esp_restart();
                }
            }
        }
    }

    void InitializePi4ioe() {
        ESP_LOGI(TAG, "Init PI4IOE");
        pi4ioe_ = new Pi4ioe(i2c_bus_, PI4IOE_ADDR);
        pi4ioe_->SetSpeakerMute(false);
    }

    void InitializeLp5562() {
        ESP_LOGI(TAG, "Init LP5562");
        lp5562_ = new Lp5562(i2c_bus_internal_, 0x30);
    }

    void InitializeSpi() {
        ESP_LOGI(TAG, "Initialize SPI bus");
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = GPIO_NUM_21;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = GPIO_NUM_15;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeGc9107Display() {
        ESP_LOGI(TAG, "Init GC9107 display");

        ESP_LOGI(TAG, "Install panel IO");
        esp_lcd_panel_io_handle_t io_handle = NULL;
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = GPIO_NUM_14;
        io_config.dc_gpio_num = GPIO_NUM_42;
        io_config.spi_mode = 0;
        io_config.pclk_hz = 40 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &io_handle));
    
        ESP_LOGI(TAG, "Install GC9A01 panel driver");
        esp_lcd_panel_handle_t panel_handle = NULL;
        gc9a01_vendor_config_t gc9107_vendor_config = {
            .init_cmds = gc9107_lcd_init_cmds,
            .init_cmds_size = sizeof(gc9107_lcd_init_cmds) / sizeof(gc9a01_lcd_init_cmd_t),
        };
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_48; // Set to -1 if not use
        panel_config.rgb_endian = LCD_RGB_ENDIAN_BGR;
        panel_config.bits_per_pixel = 16; // Implemented by LCD command `3Ah` (16/18)
        panel_config.vendor_config = &gc9107_vendor_config;

        ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(io_handle, &panel_config, &panel_handle));
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
        ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_handle, true)); 

        display_ = new SpiLcdDisplay(io_handle, panel_handle,
                                    DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            if (!press_to_talk_tool_ || !press_to_talk_tool_->IsPressToTalkEnabled()) {
                app.ToggleChatState();
            }
        });
        boot_button_.OnPressDown([this]() {
            if (press_to_talk_tool_ && press_to_talk_tool_->IsPressToTalkEnabled()) {
                Application::GetInstance().StartListening();
            }
        });
        boot_button_.OnPressUp([this]() {
            if (press_to_talk_tool_ && press_to_talk_tool_->IsPressToTalkEnabled()) {
                Application::GetInstance().StopListening();
            }
        });
    }

    void InitializeTools() {
        if (!events_storage_.Initialize()) {
            ESP_LOGW(TAG, "Events storage init failed");
        } else {
            events_storage_.PruneOldEventsOnBoot(7);
        }
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.events.add",
            "REQUIRED whenever the user asks to schedule, remind, book, or add anything to the calendar "
            "(including after you asked for a missing detail and they answered). "
            "You MUST call this tool before saying the event is saved or confirmed; never only describe "
            "success in text without a successful tool call. "
            "Use `timestamp` (unix seconds) or `date` (YYYY-MM-DD or MM-DD) + `time` in local time; "
            "`time` may be 24-hour (14:00) or 12-hour (2pm, 2:30pm). "
            "After add succeeds, the device syncs to Google Calendar when configured.",
            PropertyList({
                Property("title", kPropertyTypeString),
                Property("timestamp", kPropertyTypeInteger, 0),
                Property("date", kPropertyTypeString, std::string("")),
                Property("time", kPropertyTypeString, std::string("")),
                Property("type", kPropertyTypeString, std::string("event")),
                Property("notes", kPropertyTypeString, std::string(""))
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto title = properties["title"].value<std::string>();
                auto timestamp = properties["timestamp"].value<int>();
                auto date = properties["date"].value<std::string>();
                auto time_value = properties["time"].value<std::string>();
                auto type = properties["type"].value<std::string>();
                auto notes = properties["notes"].value<std::string>();
                time_t event_time = static_cast<time_t>(timestamp);
                if (event_time <= 0) {
                    std::string error;
                    if (!BuildLocalTimestamp(date, time_value, event_time, error)) {
                        throw std::runtime_error(error);
                    }
                }
                bool saved = events_storage_.AddEvent(title, event_time, type, notes);
                if (saved) {
                    StartEventsSyncAsync("after_event_add", false);
                }
                return saved;
            });

        mcp_server.AddTool("self.notes.add",
            "REQUIRED whenever the user asks to take a note, jot this down, remember this, save a note, "
            "or add to notes. You MUST call this tool before confirming the note is saved. "
            "Use `content` as the full note text. `title` is optional. `timestamp` is optional; if omitted, "
            "current local time is used. After add succeeds, the device syncs when cloud.calendar_url is set.",
            PropertyList({
                Property("content", kPropertyTypeString),
                Property("title", kPropertyTypeString, std::string("Note")),
                Property("timestamp", kPropertyTypeInteger, 0)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto content = properties["content"].value<std::string>();
                auto title = properties["title"].value<std::string>();
                auto timestamp = properties["timestamp"].value<int>();

                time_t note_time = static_cast<time_t>(timestamp);
                if (note_time <= 0) {
                    note_time = time(nullptr);
                }
                if (title.empty()) {
                    title = "Note";
                }

                bool saved = events_storage_.AddEvent(title, note_time, "note", content);
                if (saved) {
                    StartEventsSyncAsync("after_note_add", false);
                }
                return saved;
            });

        mcp_server.AddTool("self.events.list",
            "List local events in a time range. `range` is one of next_week, next_month, last_month, today, tomorrow, "
            "day_after_tomorrow, yesterday, on_date, custom. For on_date, pass `date` as YYYY-MM-DD. For custom, "
            "pass unix seconds in `start` and `end`.",
            PropertyList({
                Property("range", kPropertyTypeString),
                Property("date", kPropertyTypeString, std::string("")),
                Property("start", kPropertyTypeInteger, 0),
                Property("end", kPropertyTypeInteger, 0)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto range = properties["range"].value<std::string>();
                auto date = properties["date"].value<std::string>();
                auto start_param = properties["start"].value<int>();
                auto end_param = properties["end"].value<int>();
                time_t start = 0;
                time_t end = 0;
                std::string error;
                if (!ResolveRange(range, date, start_param, end_param, start, end, error)) {
                    throw std::runtime_error(error);
                }
                return events_storage_.ListEvents(start, end);
            });

        mcp_server.AddTool("self.events.delete",
            "Delete local events in a time range. `range` is one of next_week, next_month, last_month, today, "
            "tomorrow, day_after_tomorrow, yesterday, on_date, custom. For on_date, pass `date` as YYYY-MM-DD. "
            "For custom, pass unix seconds in `start` and `end`.",
            PropertyList({
                Property("range", kPropertyTypeString),
                Property("date", kPropertyTypeString, std::string("")),
                Property("start", kPropertyTypeInteger, 0),
                Property("end", kPropertyTypeInteger, 0)
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                auto range = properties["range"].value<std::string>();
                auto date = properties["date"].value<std::string>();
                auto start_param = properties["start"].value<int>();
                auto end_param = properties["end"].value<int>();
                time_t start = 0;
                time_t end = 0;
                std::string error;
                if (!ResolveRange(range, date, start_param, end_param, start, end, error)) {
                    throw std::runtime_error(error);
                }
                return events_storage_.DeleteEvents(start, end);
            });

        mcp_server.AddTool("self.events.sync",
            "Sync unsynced local events to the cloud calendar",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                cJSON* result = cJSON_CreateObject();
                std::string status = StartEventsSyncAsync("mcp", true);
                cJSON_AddStringToObject(result, "status", status.c_str());
                return result;
            });

        mcp_server.AddTool("self.events.sync_info",
            "Get event sync settings and status",
            PropertyList(),
            [this](const PropertyList&) -> ReturnValue {
                cJSON* result = cJSON_CreateObject();
                Settings cloud_settings("cloud", false);
                std::string url = cloud_settings.GetString(kCalendarWebhookKey);
                cJSON_AddStringToObject(result, "calendar_url", url.c_str());
                cJSON_AddBoolToObject(result, "sync_in_progress", events_sync_in_progress_);
                cJSON_AddNumberToObject(result, "unsynced_count",
                                        events_storage_.CountUnsyncedEvents());
                return result;
            });

        mcp_server.AddTool("self.events.set_calendar_url",
            "Set the HTTPS Web App URL used for calendar sync (saved as cloud.calendar_url). "
            "Use your Google Apps Script deployment URL ending in /exec.",
            PropertyList({
                Property("url", kPropertyTypeString),
            }),
            [](const PropertyList& properties) -> ReturnValue {
                auto url = properties["url"].value<std::string>();
                if (url.empty()) {
                    throw std::runtime_error("url must not be empty");
                }
                if (url.size() < 12 || url.compare(0, 8, "https://") != 0) {
                    throw std::runtime_error("url must start with https://");
                }
                Settings cloud_settings("cloud", true);
                cloud_settings.SetString(kCalendarWebhookKey, url);
                cJSON* result = cJSON_CreateObject();
                cJSON_AddBoolToObject(result, "ok", true);
                cJSON_AddStringToObject(result, "calendar_url", url.c_str());
                return result;
            });

        Settings cloud_settings("cloud", true);
        cloud_settings.SetString(
            kCalendarWebhookKey,
            "https://script.google.com/macros/s/AKfycbxwZXdUAQCYR7AFZjiwpAngLxNHd6D3YQVKaSuzxHSGWnnLrGNVCiZzRq60CPENu5moSg/exec");

        Settings audio_settings("audio", true);
        if (audio_settings.GetInt("output_volume", -1) == -1) {
            audio_settings.SetInt("output_volume", 50);
        }
        Settings settings("vendor", true);
        if (settings.GetInt("press_to_talk", -1) == -1) {
            settings.SetInt("press_to_talk", 1);
        }
        press_to_talk_tool_ = new PressToTalkMcpTool();
        press_to_talk_tool_->Initialize();
    }

    std::string StartEventsSyncAsync(const char* reason, bool user_initiated) {
        Settings cloud_settings("cloud", false);
        std::string url = cloud_settings.GetString(kCalendarWebhookKey);
        if (url.empty()) {
            ESP_LOGW(TAG, "cloud.%s not set", kCalendarWebhookKey);
            return "missing_url";
        }
        ESP_LOGI(TAG, "Using cloud.%s=%s", kCalendarWebhookKey, url.c_str());
        if (events_sync_in_progress_) {
            ESP_LOGI(TAG, "Events sync already in progress");
            return "in_progress";
        }
        events_sync_in_progress_ = true;
        auto* ctx = new EventsSyncContext();
        ctx->storage = &events_storage_;
        ctx->url = url;
        ctx->device_id = SystemInfo::GetDeviceId();
        ctx->in_progress = &events_sync_in_progress_;
        ctx->user_initiated = user_initiated;

        if (xTaskCreate(EventsSyncTask, "events_sync", 4096, ctx,
                        tskIDLE_PRIORITY + 1, nullptr) != pdPASS) {
            ESP_LOGW(TAG, "Failed to start sync task");
            delete ctx;
            events_sync_in_progress_ = false;
            return "failed";
        }

        ESP_LOGI(TAG, "Events sync started (%s)", reason ? reason : "unknown");
        return "started";
    }

public:
    AtomS3rEchoBaseBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        InitializeI2c();
        I2cDetect();
        CheckEchoBaseConnection();
        InitializePi4ioe();
        InitializeLp5562();
        InitializeSpi();
        InitializeGc9107Display();
        InitializeButtons();
        InitializeTools();
        GetBacklight()->RestoreBrightness();
    }

    virtual AudioCodec* GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(
            i2c_bus_, 
            I2C_NUM_1, 
            AUDIO_INPUT_SAMPLE_RATE, 
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, 
            AUDIO_I2S_GPIO_BCLK, 
            AUDIO_I2S_GPIO_WS, 
            AUDIO_I2S_GPIO_DOUT, 
            AUDIO_I2S_GPIO_DIN,
            AUDIO_CODEC_GPIO_PA, 
            AUDIO_CODEC_ES8311_ADDR, 
            false);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual Backlight *GetBacklight() override {
        static CustomBacklight backlight(lp5562_);
        return &backlight;
    }

    virtual void OnNetworkConnected() override {
        StartEventsSyncAsync("network_connected", false);
    }
};

DECLARE_BOARD(AtomS3rEchoBaseBoard);
