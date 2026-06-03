# Events Sync Summary

## Requirements Implemented
- Default to press-to-talk on AtomS3R Echo Base.
- Local event/reminder storage on SPIFFS with pruning on boot.
- MCP tools for add/list/delete/sync of events.
- Cloud sync to Google Apps Script webhook with device ID from eFuse MAC.
- Non-blocking sync in background task; return immediately to caller.
- Protect SPIFFS access with a mutex.
- Speech confirmation for user-initiated sync via a queue (no direct TTS calls from background tasks).
- Store events with sync metadata (`synced`, `last_sync_attempt`).
- Timezone fix: persist offset and convert local timestamps to UTC before sync.
- Safer SPIFFS writes (flush + fsync).
- Sync status helper (`self.events.sync_info`) with unsynced count.

## Added Flows
- Event add/list/delete via MCP tools -> SPIFFS JSON file.
- Sync:
  - MCP call returns immediately (`status=started`).
  - Background task iterates unsynced events -> POSTs to webhook.
  - On 200 OK -> mark `synced=true`.
  - On failure -> keep unsynced, log error.
  - If user-initiated -> enqueue short speech summary.
- Speech:
  - Background task enqueues text.
  - Main/audio task dequeues and speaks when idle.
  - PTT has higher priority (speech only when idle).

## Architecture Diagram (Mermaid)
```mermaid
flowchart LR
  A[MCP Tool Call] --> B[EventsStorage<br/>SPIFFS + Mutex]
  B --> C[Events Sync Task<br/>FreeRTOS]
  C --> D[HTTP POST<br/>Apps Script Webhook]
  C --> E[Update synced flags<br/>last_sync_attempt]
  C --> F[Speech Queue<br/>user-initiated only]
  F --> G[Main/Audio Task<br/>TTS]
```

## Sync Sequence Diagram (User-Initiated)
```mermaid
sequenceDiagram
  autonumber
  actor User
  participant MCP as MCP Tool<br/>self.events.sync
  participant Board as AtomS3R Board
  participant Task as EventsSyncTask
  participant Store as EventsStorage<br/>SPIFFS
  participant Net as HTTP Client
  participant TTS as Speech Queue
  participant Audio as Main/Audio Task

  User->>MCP: Invoke self.events.sync
  MCP->>Board: StartEventsSyncAsync(user_initiated=true)
  Board-->>MCP: return {status:"started"}

  Board->>Task: Create background task
  Task->>Store: Load unsynced events (mutex)
  loop for each event
    Task->>Net: POST event payload + device_id
    alt HTTP 200
      Task->>Store: Mark synced=true
    else failure
      Task->>Store: Leave synced=false, record last_sync_attempt
    end
  end
  Task->>Store: Save events.json (mutex)
  alt user initiated
    Task->>TTS: Enqueue "Synced N events. Some failed."
    Audio->>TTS: Dequeue when idle
    Audio->>Audio: Speak via TTS pipeline
  end
  Task-->>Task: vTaskDelete
```

## Sync Sequence Diagram (Auto on Network Connected)
```mermaid
sequenceDiagram
  autonumber
  participant Net as Network Manager
  participant Board as AtomS3R Board
  participant Task as EventsSyncTask
  participant Store as EventsStorage<br/>SPIFFS
  participant HTTP as HTTP Client

  Net->>Board: OnNetworkConnected()
  Board->>Board: StartEventsSyncAsync(user_initiated=false)
  Board->>Task: Create background task

  Task->>Store: Load unsynced events (mutex)
  loop for each event
    Task->>HTTP: POST event payload + device_id
    alt HTTP 200
      Task->>Store: Mark synced=true
    else failure
      Task->>Store: Leave synced=false, record last_sync_attempt
    end
  end
  Task->>Store: Save events.json (mutex)
  Task-->>Task: vTaskDelete
```

## MCP Tools
- `self.events.add`
  - Inputs: `title`, `timestamp` (unix seconds) OR `date` + `time` (local time), optional `type`, `notes`.
  - If `date` is `MM-DD`, current year is assumed.
- `self.events.list`
  - Inputs: `range` (next_week/next_month/last_month/today/tomorrow/day_after_tomorrow/yesterday/on_date/custom), plus `date` or `start/end`.
- `self.events.delete`
  - Same range semantics as list.
- `self.events.sync`
  - Non-blocking. Returns `status=started|in_progress|missing_url|failed`.
- `self.events.sync_info`
  - Returns `calendar_url`, `sync_in_progress`, `unsynced_count`.

## MCP Examples

### Add (timestamp)
```json
{
  "tool": "self.events.add",
  "title": "Math Test",
  "timestamp": 1736845200,
  "type": "event",
  "notes": "09:00 AM"
}
```
Response:
```json
true
```

### Add (date + time, local)
```json
{
  "tool": "self.events.add",
  "title": "Math Test",
  "date": "01-14",
  "time": "09:00",
  "type": "event",
  "notes": "Bring calculator"
}
```
Response:
```json
true
```

### List (next week)
```json
{
  "tool": "self.events.list",
  "range": "next_week"
}
```
Response:
```json
{
  "events": [
    {
      "title": "Math Test",
      "type": "event",
      "notes": "Bring calculator",
      "timestamp": 1736845200,
      "synced": false,
      "last_sync_attempt": 1736700000
    }
  ]
}
```

### List (specific date)
```json
{
  "tool": "self.events.list",
  "range": "on_date",
  "date": "2025-01-14"
}
```
Response:
```json
{
  "events": [
    {
      "title": "Math Test",
      "type": "event",
      "notes": "Bring calculator",
      "timestamp": 1736845200,
      "synced": true,
      "last_sync_attempt": 1736700000
    }
  ]
}
```

### Delete (last month)
```json
{
  "tool": "self.events.delete",
  "range": "last_month"
}
```
Response:
```json
3
```

### Sync
```json
{
  "tool": "self.events.sync"
}
```
Response:
```json
{
  "status": "started"
}
```

### Sync Info
```json
{
  "tool": "self.events.sync_info"
}
```
Response:
```json
{
  "calendar_url": "https://script.google.com/macros/s/...",
  "sync_in_progress": false,
  "unsynced_count": 2
}
```

## Configuration Changes
- Settings:
  - `cloud.calendar_url` (webhook URL; short key due to NVS limit)
  - `audio.output_volume` default set to 50 (AtomS3R Echo Base)
  - `vendor.press_to_talk` default enabled
  - `time.tz_off_min` stored from server time (short key to avoid NVS key-length crash)
- `sdkconfig`:
  - Flash size set to 8MB
  - Partition table `partitions/v2/8m.csv`
  - Board: `CONFIG_BOARD_TYPE_M5STACK_ATOM_S3R_ECHO_BASE=y`

## Files and Purpose
- `main/boards/atoms3r-echo-base/atoms3r_echo_base.cc`
  - MCP tool registration (`self.events.*`)
  - Non-blocking sync task
  - Webhook POST payload includes device ID
  - Date/time parsing for local input
  - Sync info tool (`sync_in_progress`, `calendar_url`, `unsynced_count`)
  - Speech queue enqueue on user-initiated sync
- `main/events_storage.cc` / `main/events_storage.h`
  - SPIFFS storage (events JSON)
  - Mutex for all file access
  - Sync metadata fields
  - `CountUnsyncedEvents`
  - `fflush` + `fsync` on writes
- `main/system_info.cc` / `main/system_info.h`
  - `GetDeviceId()` from base MAC (eFuse)
- `main/application.cc` / `main/application.h`
  - Speech queue plumbing and open-then-speak flow
  - Non-blocking handling in main/audio task
- `main/protocols/protocol.cc` / `main/protocols/protocol.h`
  - `SendTextMessage()` for TTS pipeline
- `main/ota.cc`
  - Store timezone offset (`time.tz_off_min`) from OTA server_time payload
