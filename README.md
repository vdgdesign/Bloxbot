# BloxBot AI Assistant

A voice-controlled AI buddy that lives on a tiny computer (ESP32) and can add events to your Google Calendar just by talking to it.

## What Does It Do?

- **Talk to it** — BloxBot listens to your voice commands using a microphone.
- **Understands you** — It sends your speech to an AI model in the cloud that figures out what you want.
- **Creates calendar events** — Say something like *"Add math test tomorrow at 2pm"* and it shows up on your Google Calendar automatically.
- **Shows stuff on screen** — It has a small round display that shows emojis and chat messages.
- **Wakes up on command** — Say the wake word and it starts listening.

## How It Works (The Simple Version)

```
You speak --> Microphone picks it up --> AI in the cloud understands it
    --> Device saves the event locally --> Posts it to Google Apps Script
    --> Apps Script creates the event on Google Calendar
```

## Hardware

This project runs on the **M5Stack AtomS3R + Echo Base** — a small Wi-Fi-enabled board with a microphone, speaker, and a tiny round LCD screen.

You can find it here: [M5Stack AtomS3R + Echo Base](https://docs.m5stack.com/en/atom/Atomic%20Echo%20Base)

## What You Need

- **M5Stack AtomS3R + Echo Base** (or similar ESP32-S3 board)
- **Wi-Fi** connection
- **Google Account** (for Google Calendar)
- **ESP-IDF v5.4+** installed on your computer (for building and flashing)
- **Cursor or VS Code** as your code editor

## Setup

### 1. Flash the firmware

```bash
cd BloxBot-AI-Assistant-main
idf.py build
idf.py flash monitor
```

### 2. Connect to Wi-Fi

On first boot, press the button to enter Wi-Fi config mode. Connect to the hotspot it creates and enter your Wi-Fi details.

### 3. Set up Google Apps Script

This is the bridge between your device and Google Calendar.

1. Go to [script.google.com](https://script.google.com) and create a new project.
2. Paste this code into `Code.gs`:

```javascript
const CALENDAR_ID = 'YOUR_CALENDAR_ID_HERE';

function doPost(e) {
  try {
    var data = JSON.parse(e.postData.contents);
    var title = String(data.title || 'Event');
    var ts = Number(data.timestamp);
    var start = new Date(ts * 1000);
    var end = new Date(start.getTime() + 60 * 60 * 1000);

    var cal = CalendarApp.getCalendarById(CALENDAR_ID);
    if (!cal) {
      return ContentService.createTextOutput(JSON.stringify({ ok: false, error: 'calendar not found' }))
        .setMimeType(ContentService.MimeType.JSON);
    }

    cal.createEvent(title, start, end, { description: data.notes || '' });

    return ContentService.createTextOutput(JSON.stringify({ ok: true, title: title }))
      .setMimeType(ContentService.MimeType.JSON);
  } catch (err) {
    return ContentService.createTextOutput(JSON.stringify({ ok: false, error: String(err) }))
      .setMimeType(ContentService.MimeType.JSON);
  }
}
```

3. Replace `YOUR_CALENDAR_ID_HERE` with your actual Calendar ID (find it in Google Calendar > Settings > your calendar > Integrate calendar).
4. **Deploy > New deployment > Web app**
   - Execute as: **Me**
   - Who has access: **Anyone**
5. Copy the `/exec` URL.
6. Update the URL in the firmware code at `main/boards/atoms3r-echo-base/atoms3r_echo_base.cc` (search for `calendar_url`), then rebuild and reflash.

### 4. Test it

Say: *"Add cooking event tomorrow at 3pm"*

Check the serial monitor for:
```
Calendar webhook OK (HTTP 200) ...
Sync OK for 'Cooking'
```

Then check your Google Calendar!

## Features We Added

| Feature | What it does |
|---------|-------------|
| **Voice to Calendar** | Speak an event and it lands on Google Calendar |
| **Auto-sync after add** | No need to manually trigger sync; it happens right after saving |
| **12-hour time support** | Say "2pm" or "2:30pm" instead of only "14:00" |
| **Redirect handling** | Firmware follows Google's 302 redirects so Apps Script actually runs |
| **Press to talk** | Hold the button to talk, release to stop |

## Project Structure (The Important Parts)

```
main/
  boards/
    atoms3r-echo-base/
      atoms3r_echo_base.cc    <-- Calendar sync, MCP tools, time parsing
  events_storage.cc            <-- Saves events locally on the device
  events_storage.h
  mcp_server.cc                <-- Handles tool calls from the AI model
  application.cc               <-- Main app logic, voice, display
```

## Tips for Getting Events to Work Reliably

- **Be specific in one sentence**: *"Add math test tomorrow at 2pm"* works better than splitting it across multiple messages.
- **Let the assistant finish talking** before you interrupt — it needs to complete its turn to call the calendar tool.
- **Watch the serial monitor**: if you see `% self.events.add...` followed by `Sync OK`, it worked. If you only see text replies without those lines, the AI skipped the tool call.

## Built On

This project is based on [XiaoZhi ESP32](https://github.com/78/xiaozhi-esp32), an open-source MCP-based AI chatbot platform. We added Google Calendar integration, 12-hour time parsing, and automatic post-add syncing on top of it.

## License

MIT - free to use, modify, and share.
