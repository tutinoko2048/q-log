#pragma once

#include "ll/api/mod/NativeMod.h"

#include "mc/deps/core/debug/log/LogLevel.h"

namespace q_log {

struct Config {
    int version = 1;

    bool logQueryLog    = true; // query.log / q.log
    bool logDebugOutput = true; // query.debug_output (the same stub in release builds)

    bool     levilaminaLog   = true;             // write to the mod's LeviLamina logger (logs/latest.log, console)
    bool     contentLog      = true;             // write to the game's content log (GUI / file, if enabled there)
    LogLevel contentLogLevel = LogLevel::Inform; // Verbose, Inform, Warning or Error

    // LeviLamina log only (the content log always prints its scope, in full)
    bool showScope      = true; // print the content log scope: what is evaluating which script
    int  maxScopeLength = 200;  // 0 = unlimited. Longer scripts are cut down to their statements that log.
    bool showActor      = true; // print the type of the entity the expression runs on
    bool flush          = true; // flush the log file after every line, so it can be tailed live

    bool onlyOnChange     = false; // per call site: log only when the value differs from last time
    int  maxLogsPerSecond = 200;   // 0 = unlimited. q.log in an animation runs every frame.

    bool selfTest = false; // on enable: run a few q.log expressions through the game's Molang
};

class QLog {
public:
    static QLog& getInstance();

    QLog() : mSelf(*ll::mod::NativeMod::current()) {}

    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }
    [[nodiscard]] Config const&       config() const { return mConfig; }

    bool load();
    bool enable();
    bool disable();
    bool unload();

private:
    ll::mod::NativeMod& mSelf;
    Config              mConfig;
};

} // namespace q_log
