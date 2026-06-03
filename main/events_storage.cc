#include "events_storage.h"

#include <cstdio>
#include <ctime>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

#include <esp_log.h>
#include <esp_spiffs.h>

#include <cJSON.h>

namespace {
constexpr const char* kTag = "EventsStorage";
constexpr const char* kPartitionLabel = "events";
constexpr const char* kBasePath = "/spiffs";
constexpr const char* kEventsPath = "/spiffs/events.json";
constexpr time_t kMinValidEpoch = 1609459200; // 2021-01-01
}

bool EventsStorage::Initialize() {
    if (!mutex_) {
        mutex_ = xSemaphoreCreateMutex();
        if (!mutex_) {
            ESP_LOGE(kTag, "Failed to create events mutex");
            return false;
        }
    }

    esp_vfs_spiffs_conf_t conf = {};
    conf.base_path = kBasePath;
    conf.partition_label = kPartitionLabel;
    conf.max_files = 4;
    conf.format_if_mount_failed = true;

    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to mount SPIFFS (%s)", esp_err_to_name(err));
        return false;
    }

    size_t total = 0;
    size_t used = 0;
    err = esp_spiffs_info(kPartitionLabel, &total, &used);
    if (err == ESP_OK) {
        ESP_LOGI(kTag, "SPIFFS mounted, total=%u, used=%u", (unsigned)total, (unsigned)used);
    }
    initialized_ = true;
    return true;
}

void EventsStorage::PruneOldEventsOnBoot(int retention_days) {
    if (!initialized_) {
        return;
    }
    std::string json;
    if (!LoadEvents(json)) {
        SaveEvents("{\"events\":[]}");
        return;
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(json.c_str()), cJSON_Delete);
    if (!root) {
        ESP_LOGW(kTag, "Invalid events JSON, resetting");
        SaveEvents("{\"events\":[]}");
        return;
    }

    cJSON* events = nullptr;
    if (cJSON_IsArray(root.get())) {
        events = root.get();
    } else if (cJSON_IsObject(root.get())) {
        events = cJSON_GetObjectItem(root.get(), "events");
    }

    if (!events || !cJSON_IsArray(events)) {
        ESP_LOGW(kTag, "Events JSON missing array, resetting");
        SaveEvents("{\"events\":[]}");
        return;
    }

    time_t now = time(nullptr);
    if (now < kMinValidEpoch) {
        ESP_LOGW(kTag, "System time not set, skipping prune");
        return;
    }

    time_t cutoff = now - static_cast<time_t>(retention_days) * 24 * 60 * 60;
    bool changed = false;

    for (int i = cJSON_GetArraySize(events) - 1; i >= 0; --i) {
        cJSON* item = cJSON_GetArrayItem(events, i);
        cJSON* ts = cJSON_GetObjectItem(item, "timestamp");
        if (cJSON_IsNumber(ts) && static_cast<time_t>(ts->valuedouble) < cutoff) {
            cJSON_DeleteItemFromArray(events, i);
            changed = true;
        }
    }

    if (changed) {
        std::unique_ptr<char, decltype(&free)> out(cJSON_PrintUnformatted(root.get()), free);
        if (out) {
            SaveEvents(out.get());
        }
    }
}

bool EventsStorage::AddEvent(const std::string& title, std::time_t timestamp,
                             const std::string& type, const std::string& notes) {
    if (!initialized_) {
        return false;
    }
    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) {
        return false;
    }

    std::string json;
    if (!LoadEvents(json)) {
        json = "{\"events\":[]}";
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(json.c_str()), cJSON_Delete);
    if (!root) {
        root.reset(cJSON_CreateObject());
    }

    cJSON* events = nullptr;
    if (cJSON_IsArray(root.get())) {
        events = root.get();
    } else {
        events = cJSON_GetObjectItem(root.get(), "events");
        if (!events || !cJSON_IsArray(events)) {
            events = cJSON_CreateArray();
            cJSON_AddItemToObject(root.get(), "events", events);
        }
    }

    cJSON* item = cJSON_CreateObject();
    std::string safe_type = type.empty() ? "event" : type;
    cJSON_AddStringToObject(item, "title", title.c_str());
    cJSON_AddStringToObject(item, "type", safe_type.c_str());
    if (!notes.empty()) {
        cJSON_AddStringToObject(item, "notes", notes.c_str());
    }
    cJSON_AddNumberToObject(item, "timestamp", static_cast<double>(timestamp));
    cJSON_AddBoolToObject(item, "synced", false);
    cJSON_AddItemToArray(events, item);

    std::unique_ptr<char, decltype(&free)> out(cJSON_PrintUnformatted(root.get()), free);
    if (!out) {
        xSemaphoreGive(mutex_);
        return false;
    }
    bool saved = SaveEvents(out.get());
    xSemaphoreGive(mutex_);
    return saved;
}

cJSON* EventsStorage::ListEvents(std::time_t start, std::time_t end) {
    cJSON* result = cJSON_CreateObject();
    cJSON* out_events = cJSON_CreateArray();
    cJSON_AddItemToObject(result, "events", out_events);

    if (!initialized_) {
        return result;
    }
    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) {
        return result;
    }

    std::string json;
    if (!LoadEvents(json)) {
        xSemaphoreGive(mutex_);
        return result;
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(json.c_str()), cJSON_Delete);
    if (!root) {
        xSemaphoreGive(mutex_);
        return result;
    }

    cJSON* events = nullptr;
    if (cJSON_IsArray(root.get())) {
        events = root.get();
    } else if (cJSON_IsObject(root.get())) {
        events = cJSON_GetObjectItem(root.get(), "events");
    }

    if (!events || !cJSON_IsArray(events)) {
        xSemaphoreGive(mutex_);
        return result;
    }

    for (int i = 0; i < cJSON_GetArraySize(events); ++i) {
        cJSON* item = cJSON_GetArrayItem(events, i);
        cJSON* ts = cJSON_GetObjectItem(item, "timestamp");
        if (!cJSON_IsNumber(ts)) {
            continue;
        }
        std::time_t value = static_cast<std::time_t>(ts->valuedouble);
        if (value < start || value > end) {
            continue;
        }
        cJSON_AddItemToArray(out_events, cJSON_Duplicate(item, 1));
    }

    xSemaphoreGive(mutex_);
    return result;
}

int EventsStorage::DeleteEvents(std::time_t start, std::time_t end) {
    if (!initialized_) {
        return 0;
    }
    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) {
        return 0;
    }

    std::string json;
    if (!LoadEvents(json)) {
        xSemaphoreGive(mutex_);
        return 0;
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(json.c_str()), cJSON_Delete);
    if (!root) {
        xSemaphoreGive(mutex_);
        return 0;
    }

    cJSON* events = nullptr;
    if (cJSON_IsArray(root.get())) {
        events = root.get();
    } else if (cJSON_IsObject(root.get())) {
        events = cJSON_GetObjectItem(root.get(), "events");
    }

    if (!events || !cJSON_IsArray(events)) {
        xSemaphoreGive(mutex_);
        return 0;
    }

    int removed = 0;
    for (int i = cJSON_GetArraySize(events) - 1; i >= 0; --i) {
        cJSON* item = cJSON_GetArrayItem(events, i);
        cJSON* ts = cJSON_GetObjectItem(item, "timestamp");
        if (!cJSON_IsNumber(ts)) {
            continue;
        }
        std::time_t value = static_cast<std::time_t>(ts->valuedouble);
        if (value >= start && value <= end) {
            cJSON_DeleteItemFromArray(events, i);
            removed++;
        }
    }

    if (removed > 0) {
        std::unique_ptr<char, decltype(&free)> out(cJSON_PrintUnformatted(root.get()), free);
        if (out) {
            SaveEvents(out.get());
        }
    }
    xSemaphoreGive(mutex_);
    return removed;
}

EventsStorage::SyncResult EventsStorage::SyncUnsyncedEvents(
    const std::function<bool(const EventPayload&, std::string& error)>& sender) {
    SyncResult result;
    if (!initialized_) {
        return result;
    }
    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) {
        return result;
    }

    std::string json;
    if (!LoadEvents(json)) {
        xSemaphoreGive(mutex_);
        return result;
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(json.c_str()), cJSON_Delete);
    if (!root) {
        xSemaphoreGive(mutex_);
        return result;
    }

    cJSON* events = nullptr;
    if (cJSON_IsArray(root.get())) {
        events = root.get();
    } else if (cJSON_IsObject(root.get())) {
        events = cJSON_GetObjectItem(root.get(), "events");
    }

    if (!events || !cJSON_IsArray(events)) {
        xSemaphoreGive(mutex_);
        return result;
    }

    bool changed = false;
    std::time_t now = time(nullptr);

    for (int i = 0; i < cJSON_GetArraySize(events); ++i) {
        cJSON* item = cJSON_GetArrayItem(events, i);
        if (!cJSON_IsObject(item)) {
            continue;
        }

        cJSON* synced_item = cJSON_GetObjectItem(item, "synced");
        if (cJSON_IsTrue(synced_item)) {
            continue;
        }

        cJSON* title_item = cJSON_GetObjectItem(item, "title");
        cJSON* ts_item = cJSON_GetObjectItem(item, "timestamp");
        if (!cJSON_IsString(title_item) || !cJSON_IsNumber(ts_item)) {
            ESP_LOGW(kTag, "Skipping event with missing title or timestamp");
            continue;
        }

        EventPayload payload;
        payload.title = title_item->valuestring;
        payload.timestamp = static_cast<std::time_t>(ts_item->valuedouble);

        cJSON* type_item = cJSON_GetObjectItem(item, "type");
        if (cJSON_IsString(type_item)) {
            payload.type = type_item->valuestring;
        } else {
            payload.type = "event";
        }

        cJSON* notes_item = cJSON_GetObjectItem(item, "notes");
        if (cJSON_IsString(notes_item)) {
            payload.notes = notes_item->valuestring;
        }

        cJSON* last_attempt = cJSON_GetObjectItem(item, "last_sync_attempt");
        if (cJSON_IsNumber(last_attempt)) {
            cJSON_SetNumberValue(last_attempt, static_cast<double>(now));
        } else {
            cJSON_ReplaceItemInObject(item, "last_sync_attempt",
                                      cJSON_CreateNumber(static_cast<double>(now)));
        }
        changed = true;

        if (!synced_item || !cJSON_IsBool(synced_item)) {
            cJSON_ReplaceItemInObject(item, "synced", cJSON_CreateBool(false));
            synced_item = cJSON_GetObjectItem(item, "synced");
            changed = true;
        }

        result.attempted++;
        std::string error;
        if (sender(payload, error)) {
            cJSON_ReplaceItemInObject(item, "synced", cJSON_CreateBool(true));
            result.synced++;
            changed = true;
        } else {
            cJSON_ReplaceItemInObject(item, "synced", cJSON_CreateBool(false));
            result.failed_titles.push_back(payload.title);
            changed = true;
        }
    }

    if (changed) {
        std::unique_ptr<char, decltype(&free)> out(cJSON_PrintUnformatted(root.get()), free);
        if (out) {
            SaveEvents(out.get());
        }
    }

    xSemaphoreGive(mutex_);
    return result;
}

int EventsStorage::CountUnsyncedEvents() {
    if (!initialized_) {
        return 0;
    }
    if (xSemaphoreTake(mutex_, portMAX_DELAY) != pdTRUE) {
        return 0;
    }

    std::string json;
    if (!LoadEvents(json)) {
        xSemaphoreGive(mutex_);
        return 0;
    }

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(json.c_str()), cJSON_Delete);
    if (!root) {
        xSemaphoreGive(mutex_);
        return 0;
    }

    cJSON* events = nullptr;
    if (cJSON_IsArray(root.get())) {
        events = root.get();
    } else if (cJSON_IsObject(root.get())) {
        events = cJSON_GetObjectItem(root.get(), "events");
    }

    if (!events || !cJSON_IsArray(events)) {
        xSemaphoreGive(mutex_);
        return 0;
    }

    int count = 0;
    for (int i = 0; i < cJSON_GetArraySize(events); ++i) {
        cJSON* item = cJSON_GetArrayItem(events, i);
        cJSON* synced_item = cJSON_GetObjectItem(item, "synced");
        if (!cJSON_IsTrue(synced_item)) {
            count++;
        }
    }

    xSemaphoreGive(mutex_);
    return count;
}

bool EventsStorage::LoadEvents(std::string& out_json) {
    struct stat st;
    if (stat(kEventsPath, &st) != 0) {
        return false;
    }

    FILE* f = fopen(kEventsPath, "r");
    if (!f) {
        ESP_LOGE(kTag, "Failed to open events file");
        return false;
    }

    out_json.resize(static_cast<size_t>(st.st_size));
    size_t read = fread(out_json.data(), 1, out_json.size(), f);
    fclose(f);
    if (read != out_json.size()) {
        ESP_LOGW(kTag, "Short read on events file");
    }
    return true;
}

bool EventsStorage::SaveEvents(const std::string& json) {
    FILE* f = fopen(kEventsPath, "w");
    if (!f) {
        ESP_LOGE(kTag, "Failed to write events file");
        return false;
    }
    fwrite(json.data(), 1, json.size(), f);
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    return true;
}
