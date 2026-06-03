#ifndef EVENTS_STORAGE_H
#define EVENTS_STORAGE_H

#include <cstddef>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

class EventsStorage {
public:
    struct EventPayload {
        std::string title;
        std::time_t timestamp = 0;
        std::string type;
        std::string notes;
    };

    struct SyncResult {
        int attempted = 0;
        int synced = 0;
        std::vector<std::string> failed_titles;
    };

    bool Initialize();
    void PruneOldEventsOnBoot(int retention_days = 7);
    bool AddEvent(const std::string& title, std::time_t timestamp,
                  const std::string& type, const std::string& notes);
    cJSON* ListEvents(std::time_t start, std::time_t end);
    int DeleteEvents(std::time_t start, std::time_t end);
    SyncResult SyncUnsyncedEvents(const std::function<bool(const EventPayload&, std::string& error)>& sender);
    int CountUnsyncedEvents();

private:
    bool LoadEvents(std::string& out_json);
    bool SaveEvents(const std::string& json);
    bool initialized_ = false;
    SemaphoreHandle_t mutex_ = nullptr;
};

#endif // EVENTS_STORAGE_H
