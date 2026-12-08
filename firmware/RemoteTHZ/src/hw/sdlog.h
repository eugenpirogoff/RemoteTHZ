// microSD logging. One session (every start) = up to three new files under /thz,
// named <number>_<local date>_<time>:
//   <name>.log         raw frames in candump format: "(sec.usec) can0 180#3100FA000C0021"
//                    (readable by can-utils, SavvyCAN, python-can)
//   <name>.csv         decoded frames: time,dir,can_id,sender,type,target,prop,name,raw,value
//                    plus EV rows (dir=EV, type=event): session, bus state/errors,
//                    bus statistics every 60 s, writes, WiFi, clock sync
//   <name>.values.csv  snapshot of every entity of the model every 10 s (wide format)
#pragma once
#include <Arduino.h>

#include <functional>

#include <vector>

#include "../thz/store.h"
#include "can_bus.h"

namespace sdlog {

enum class Mode : uint8_t { Off, Raw, Decoded, Both };
const char* modeName(Mode m);
Mode modeFromName(const char* s);

struct Filter {
    int node = -1;          // only frames sent by or addressed to this node, -1 = all
    uint16_t prop = 0;      // only this property, 0 = all
    bool changesOnly = false;  // decoded log: only values that changed
    bool includeTx = true;     // include our own requests/writes
};

bool mount();
bool mounted();
uint64_t totalBytes();
uint64_t usedBytes();

bool start(Mode mode, const Filter& filter, const String& header);
void stop();
bool active();
Mode mode();
const Filter& filter();
String currentName();  // e.g. "0019_2026-12-08_21-15" (new for every start; "0019" without a clock)
uint32_t bytesWritten();
uint32_t linesWritten();
uint32_t dropped();

void log(const canbus::Frame& f, const thz::FrameResult& r);
// EV row in the decoded log, e.g. event("write", "STEIGUNG_HK1=0.3 raw=0x001e").
void event(const char* name, const String& text);
void tick();  // flush, values snapshot, bus health

struct FileInfo {
    String name;
    uint32_t size;
};
std::vector<FileInfo> list();
// Every file in the log directory, unsorted, without building a list in RAM.
void forEachFile(const std::function<void(const char* name, uint32_t size)>& fn);
bool remove(const String& name);
// Deletes every log file except the session being recorded. Returns the count; freed bytes in *bytes.
int removeAll(uint64_t* bytes = nullptr);
String path(const String& name);  // "/thz/<name>" if name is a plain log file name, "" otherwise

}  // namespace sdlog
