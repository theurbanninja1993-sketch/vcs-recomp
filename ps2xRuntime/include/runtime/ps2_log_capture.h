#pragma once

// Logs a player can send: everything the port prints (stdout and stderr,
// which the Windows build otherwise drops - it has no console) is copied to
// <config>/logs/session-latest.log as it happens; the run before is kept as
// session-previous.log, so a freeze or crash can be reported after a restart.
// A watchdog notes in the log when the game stops presenting frames. The
// settings panel's Debug tab writes a report (system, GPU, settings, mods,
// frame rate, log tail) and can record frame timings.

#include <filesystem>
#include <string>

// Main thread, first thing at startup (after --prepare): starts the capture
// and the watchdog. Safe to call once; later calls do nothing.
void ps2LogCaptureStart(int argc, char **argv);

// <config>/logs (created).
std::filesystem::path ps2LogDirectory();

// The last `maxBytes` of this session's output.
std::string ps2LogCaptureTail(size_t maxBytes);

// Window thread: writes logs/report-<date>-<time>.txt and returns its path
// ("" on failure, with `error` set). `displayInfo`: lines about the window,
// monitor and controllers (the caller has the window library).
std::string ps2WriteDebugReport(const std::string &displayInfo, std::string &error);

// Frame-timing recording (the PS2X_PERF_LOG format, every 5 s) to
// logs/perf-<date>-<time>.txt, switchable while the game runs.
void ps2PerfRecordingSet(bool on);
bool ps2PerfRecordingOn();
// The file to append to: PS2X_PERF_LOG if set, else the recording's, else
// null. Read by the runtime once per frame.
const char *ps2PerfLogPath();

// For the Debug tab: frames per second over the last second, seconds since
// the game last presented a frame, and this session's log file.
double ps2LogRecentFps();
// CPU time the calling thread has used, in seconds (for busy vs waiting).
double ps2ThreadCpuSeconds();
double ps2LogSecondsSinceFrame();
std::filesystem::path ps2LogSessionPath();
class PS2Runtime;
// The runtime whose game state the watchdog and the report describe (the
// game threads' status, wait reason, PC and RA, as the F1 debugger shows).
void ps2LogSetRuntime(PS2Runtime *runtime);
// The newest crash report from an earlier run ("" if none). Crash reports
// (logs/crash-<date>-<time>.txt, plus a .dmp minidump on Windows) are written
// by a handler installed at startup; PS2X_NO_CRASH_HANDLER=1 leaves crashes
// to an attached debugger.
std::filesystem::path ps2LogLastCrashReport();
