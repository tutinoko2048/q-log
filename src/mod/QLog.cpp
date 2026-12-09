// q-log: makes Molang's query.log (q.log) actually log.
//
// In release builds of the game the accessor registered for "query.log" (and "query.debug_output",
// which shares the same code) only evaluates its argument as a float and returns it: the logging
// call is compiled out. This mod swaps that accessor for one that logs the value to the mod's
// LeviLamina logger and to the game's content log, and then returns exactly what the stub returned.
//
// How the accessor is swapped:
//   - ExpressionNode::registerQueryFunction is hooked in load(). LeviLamina loads mods from its
//     DllMain, i.e. before the game's main(), so the hook is in place when
//     ExpressionNode::_initializeMolangQueries registers the queries.
//   - Fallback in enable(): if a query was registered without passing through the hook, its
//     entry in ExpressionNode::mQueryFunctionAccessors is patched in place. Compiled expressions
//     hold a pointer to the std::function inside that map, so in-place assignment reaches them too.

#include "mod/QLog.h"

#include "ll/api/Config.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/memory/Signature.h"
#include "ll/api/mod/RegisterHelper.h"

#include "mc/deps/core/debug/log/ContentLog.h"
#include "mc/deps/core/debug/log/LogArea.h"
#include "mc/deps/core/debug/log/LogLevel.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/molang/MolangVersion.h"
#include "mc/util/MolangQueryFunction.h"
#include "mc/util/MolangQueryFunctionReturnType.h"
#include "mc/util/MolangScriptArg.h"
#include "mc/util/MolangScriptArgType.h"
#include "mc/util/molang/ExpressionNode.h"
#include "mc/util/molang/IComplexExpression.h"
#include "mc/util/molang/MolangParseConfig.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/RenderParams.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace q_log {

namespace {

using Accessor = std::function<MolangScriptArg const&(RenderParams&, std::vector<ExpressionNode> const&)>;

struct Target {
    std::string_view name;   // registered query name
    std::string_view label;  // what the log line calls it
    bool Config::* enabled;  // config switch
    Accessor       original; // the game's stub, kept so unload() can put it back
    Accessor (*make)();      // our replacement
};

std::atomic_bool gActive{false};

// The game keeps its ContentLog in a ServiceLocator that has no symbol, so the instance is
// taken from the constructor instead (there is exactly one, built once during startup).
// Since 1.26.60 the constructor has no symbol either; it is found by its code (see
// ContentLogCtorHook).
std::atomic<ContentLog*> gContentLog{nullptr};
std::atomic_uint         gCallCount{0};

ll::io::Logger& logger() { return QLog::getInstance().getSelf().getLogger(); }
Config const&   cfg() { return QLog::getInstance().config(); }

constexpr std::array<std::string_view, 18> kVariantNames{
    "Matrix",
    "MaterialVariants",
    "ActorArrayPtr",
    "ActorIdArrayPtr",
    "ArrayVariable",
    "ClientTextureSet",
    "ContextVariable",
    "DataDrivenGeometry",
    "EntityVariable",
    "GeometryVariable",
    "MaterialVariable",
    "MemberAccessor",
    "MemberArray",
    "QueryFunctionPtr",
    "TempVariable",
    "TextureVariable",
    "OffsetPlaceholder",
    "ResourceOffset",
};

// Molang strings only exist as hashes at run time. The parse hook below records every string
// literal it sees, so a hash can be turned back into its text.
std::mutex                              gLiteralMutex;
std::unordered_map<uint64, std::string> gLiterals;

void collectLiterals(std::string_view expression) {
    for (size_t pos = 0; (pos = expression.find('\'', pos)) != std::string_view::npos;) {
        size_t const end = expression.find('\'', pos + 1);
        if (end == std::string_view::npos) break;
        auto const literal = expression.substr(pos + 1, end - pos - 1);
        {
            std::lock_guard lock{gLiteralMutex};
            gLiterals.try_emplace(HashedString::computeHash(literal), literal);
        }
        pos = end + 1;
    }
}

std::string describe(MolangScriptArg const& value) {
    switch (value.mType) {
    case MolangScriptArgType::Float:
        return fmt::format("{}", value.mPOD.mFloat);
    case MolangScriptArgType::HashType64: {
        std::lock_guard lock{gLiteralMutex};
        if (auto it = gLiterals.find(value.mPOD.mHashType64); it != gLiterals.end()) {
            return fmt::format("'{}'", it->second);
        }
        return fmt::format("<string hash {:#018x}>", value.mPOD.mHashType64);
    }
    case MolangScriptArgType::MolangLoopBreak:
        return "<break>";
    case MolangScriptArgType::MolangLoopContinue:
        return "<continue>";
    case MolangScriptArgType::MolangActorPtr: {
        Actor* actor = value.mPOD.mActorPtr;
        return actor ? fmt::format("<actor {}>", actor->getTypeName()) : "<actor null>";
    }
    case MolangScriptArgType::MolangActorIdPtr:
        return fmt::format("<actor id {}>", value.mPOD.mActorId);
    case MolangScriptArgType::MolangItemStackBasePtr:
        return "<item stack>";
    case MolangScriptArgType::Variant: {
        auto index = value.mData.index();
        return fmt::format("<{}>", index < kVariantNames.size() ? kVariantNames[index] : "variant");
    }
    default:
        return "<unset>";
    }
}

// Rate limit and change detection. One mutex: Molang runs on the client, server and worker threads.
std::mutex                                   gMutex;
std::unordered_map<void const*, std::string> gLastValue; // key: argument node (the call site)
std::chrono::steady_clock::time_point        gWindowStart;
int                                          gWindowCount = 0;
int                                          gSuppressed  = 0;

// Returns false when the line should be dropped.
bool admit(void const* site, std::string const& text) {
    std::lock_guard lock{gMutex};
    if (cfg().onlyOnChange) {
        auto [it, inserted] = gLastValue.try_emplace(site, text);
        if (!inserted) {
            if (it->second == text) return false;
            it->second = text;
        }
    }
    if (int limit = cfg().maxLogsPerSecond; limit > 0) {
        auto now = std::chrono::steady_clock::now();
        if (now - gWindowStart >= std::chrono::seconds(1)) {
            if (gSuppressed > 0) {
                logger().warn("{} more log calls were dropped (maxLogsPerSecond = {})", gSuppressed, limit);
            }
            gWindowStart = now;
            gWindowCount = 0;
            gSuppressed  = 0;
        }
        if (++gWindowCount > limit) {
            ++gSuppressed;
            return false;
        }
    }
    return true;
}

// ---- content log scope -------------------------------------------------------------------------
// While the game evaluates an expression it keeps a stack of "content log scopes" for the thread:
// what is being rendered or ticked ("minecraft:player.0...") and the text of the expression that
// is running. ContentLog puts them in front of every line; they are just as useful in our own
// log, because they say which q.log this is.
//
// ContentLog::ScopeHandler::getScope has no symbol, so it is found by its code. (Going through
// ContentLog::_writeToLog, its caller, does not work: the address LeviLamina gives for a game
// function is a thunk, not the function's code.) The signature is the part right after the
// prologue, 0x1d bytes into the function; it is unique in 1.26.51 and 1.26.60:
//     mov  rsi, rdx                    ; the std::string to return
//     add  rcx, 0x10                   ; ScopeHandler::mThreadSpecificData
//     call InstancedThreadLocal::get
//     mov  r10, rsi
//     xorps xmm0, xmm0 / movups [rsi], xmm0 / mov qword [rsi+0x10], 0 / mov qword [rsi+0x18], 15
using GetScope     = void (*)(ContentLog::ScopeHandler* self, void* result);
GetScope gGetScope = nullptr;

GetScope findGetScope() {
    using namespace ll::literals::memory_literals;
    constexpr ptrdiff_t kOffsetInFunction = 0x1d;
    auto*               match             = static_cast<unsigned char*>(
        "48 89 D6 48 83 C1 10 E8 ? ? ? ? 49 89 F2 0F 57 C0 0F 11 06 48 C7 46 10 00 00 00 00 48 C7 46 18 0F 00 00 00"_sig
            .resolve(true)
    );
    if (!match) return nullptr;
    auto* function = match - kOffsetInFunction;
    if (*function != 0x55) return nullptr; // push rbp
    return reinterpret_cast<GetScope>(function);
}

// The scope stack of the calling thread, parts joined with " | ". Empty when unavailable.
std::string currentScope() {
    ContentLog* contentLog = gContentLog.load();
    if (!gGetScope || !contentLog) return {};
    ContentLog::ScopeHandler* handler = contentLog->mScopeHandler.get();
    if (!handler) return {};
    // getScope is a member function returning std::string: rcx = this, rdx = where to build it.
    alignas(std::string) std::byte raw[sizeof(std::string)];
    gGetScope(handler, raw);
    auto*       scope  = std::launder(reinterpret_cast<std::string*>(raw));
    std::string result = std::move(*scope);
    std::destroy_at(scope);
    return result;
}

bool containsNoCase(std::string_view text, std::string_view needle) {
    auto it = std::search(text.begin(), text.end(), needle.begin(), needle.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == b;
    });
    return it != text.end();
}

bool mentionsLog(std::string_view text) {
    return containsNoCase(text, ".log") || containsNoCase(text, ".debug_output");
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    return text;
}

// One scope part is often a whole script (the player's pre_animation is about 1000 characters).
// A part that is too long is cut down to its statements that log, then truncated.
std::string shortenScopePart(std::string_view part, size_t maxLength) {
    if (maxLength == 0 || part.size() <= maxLength) return std::string{part};
    std::string out;
    if (mentionsLog(part)) {
        size_t statements = 0, kept = 0;
        for (size_t pos = 0; pos <= part.size();) {
            size_t const end       = std::min(part.find(';', pos), part.size());
            auto const   statement = trim(part.substr(pos, end - pos));
            pos                    = end + 1;
            if (statement.empty()) continue;
            ++statements;
            if (!mentionsLog(statement)) continue;
            if (kept++ > 0) out += "; ";
            out += statement;
        }
        if (kept < statements) out = "... " + out + " ...";
    } else {
        out = part;
    }
    if (out.size() > maxLength) {
        out.resize(maxLength);
        out += "...";
    }
    return out;
}

std::string formatScope(std::string_view scope, size_t maxLength) {
    static constexpr std::string_view kSeparator{" | "};
    std::string                       out;
    for (size_t pos = 0; pos <= scope.size();) {
        size_t const end  = std::min(scope.find(kSeparator, pos), scope.size());
        auto const   part = trim(scope.substr(pos, end - pos));
        pos               = end + kSeparator.size();
        if (part.empty()) continue; // evaluating the argument pushes an empty scope
        if (!out.empty()) out += kSeparator;
        out += shortenScopePart(part, maxLength);
    }
    return out;
}

// Same evaluation as the inlined code in the game's stub. (ExpressionNode::evalGeneric from
// LeviLamina does std::get<0> first, which throws when the node is a constant float.)
MolangScriptArg const& eval(ExpressionNode const& node, RenderParams& params, float& constant, bool& isConstant) {
    auto const& impl = *node.mImpl;
    isConstant       = impl.index() == 1;
    if (isConstant) {
        constant = std::get<1>(impl);
        return MolangScriptArg::mDefaultReturnValue_float0();
    }
    if (impl.index() == 0) {
        if (auto const& complex = std::get<0>(impl)) return complex->evalGeneric(params);
    }
    return MolangScriptArg::mDefaultReturnValue_float0();
}

MolangScriptArg const&
logAccessor(Target const& target, RenderParams& params, std::vector<ExpressionNode> const& args) {
    if (args.empty()) return MolangScriptArg::mDefaultReturnValue_float0();
    auto const& node = args[0];

    float                  constant   = 0.0f;
    bool                   isConstant = false;
    MolangScriptArg const& value      = eval(node, params, constant, isConstant);
    // The stub reads the result's POD as a float whatever its type is. Read it before logging:
    // `value` may live in params.mScratchValue, which is written below.
    float const result = isConstant ? constant : value.mPOD.mFloat;

    ++gCallCount;
    if (gActive && cfg().*(target.enabled)) {
        try {
            std::string text = isConstant ? fmt::format("{}", constant) : describe(value);
            if (admit(&node, text)) {
                // The argument no longer knows its own text (the parser keeps it for whole
                // expressions only); the content log scope shows the script instead.
                std::string line = fmt::format("{} = {}", target.label, text);
                if (cfg().showActor) {
                    if (Actor* actor = params.mActor) line += fmt::format("  [{}]", actor->getTypeName());
                }
                if (cfg().levilaminaLog) {
                    std::string scope;
                    if (cfg().showScope) {
                        scope = formatScope(currentScope(), static_cast<size_t>(std::max(cfg().maxScopeLength, 0)));
                    }
                    if (scope.empty()) {
                        logger().info("{}", line);
                    } else {
                        logger().info("{}  @ {}", line, scope);
                    }
                    if (cfg().flush) logger().flush(); // the file sink buffers; nothing shows until exit otherwise
                }
                if (cfg().contentLog) {
                    // What the stripped code did. ContentLog prefixes the line with the current
                    // content log scope, which during evaluation is where the expression came from.
                    if (ContentLog* contentLog = gContentLog.load(); contentLog && contentLog->mEnabled) {
                        contentLog->log(false, cfg().contentLogLevel, LogArea::Molang, "%s", line.c_str());
                    }
                }
            }
        } catch (...) {
            // never let a logging problem escape into the game's Molang evaluation
        }
    }

    auto& scratch            = *params.mScratchValue;
    scratch.mType            = MolangScriptArgType::Float;
    scratch.mPOD.mHashType64 = 0;
    scratch.mPOD.mFloat      = result;
    return scratch;
}

Accessor makeLogAccessor();
Accessor makeDebugOutputAccessor();

std::array<Target, 2> gTargets{
    Target{"query.log",          "q.log",          &Config::logQueryLog,    {}, &makeLogAccessor        },
    Target{"query.debug_output", "q.debug_output", &Config::logDebugOutput, {}, &makeDebugOutputAccessor},
};

// Captureless lambdas: small enough to live inside the std::function, nothing to allocate.
Accessor makeLogAccessor() {
    return [](RenderParams& params, std::vector<ExpressionNode> const& args) -> MolangScriptArg const& {
        return logAccessor(gTargets[0], params, args);
    };
}
Accessor makeDebugOutputAccessor() {
    return [](RenderParams& params, std::vector<ExpressionNode> const& args) -> MolangScriptArg const& {
        return logAccessor(gTargets[1], params, args);
    };
}

Target* findTarget(std::string_view name) {
    for (auto& target : gTargets) {
        if (target.name == name) return &target;
    }
    return nullptr;
}

LL_STATIC_HOOK(
    RegisterQueryFunctionHook,
    HookPriority::Normal,
    &ExpressionNode::registerQueryFunction,
    MolangQueryFunction&,
    std::string_view                  queryFunctionName,
    Accessor                          accessor,
    std::string_view                  documentation,
    MolangQueryFunctionReturnType     returnType,
    HashedString                      querySetIdentifier,
    uint64                            minArgumentCount,
    uint64                            maxArgumentCount,
    std::initializer_list<int> const& experiments
) {
    if (Target* target = findTarget(queryFunctionName)) {
        target->original = accessor;
        accessor         = target->make();
        logger().info("Replaced the accessor of {} at registration", target->name);
    }
    return origin(
        queryFunctionName,
        std::move(accessor),
        documentation,
        returnType,
        std::move(querySetIdentifier),
        minArgumentCount,
        maxArgumentCount,
        experiments
    );
}

// ContentLog::ContentLog(). The signature is its start, up to `mEnabled = false`: the vftable
// store, the make_shared of the base's control block and the field initialisation. Unique and
// unchanged in 1.26.51 and 1.26.60.
using namespace ll::literals::memory_literals;
LL_TYPE_INSTANCE_HOOK(
    ContentLogCtorHook,
    HookPriority::Normal,
    ContentLog,
    "55 56 57 48 83 EC 50 48 8D 6C 24 50 48 C7 45 F8 FE FF FF FF 48 89 CF 48 8D 05 ? ? ? ? 48 89 01 "
    "48 8B 0D ? ? ? ? 48 8B 01 48 8B 40 08 BA 18 00 00 00 FF 15 ? ? ? ? 48 85 C0 0F 84 ? ? ? ? "
    "48 B9 01 00 00 00 01 00 00 00 48 89 48 08 48 8D 0D ? ? ? ? 48 89 08 48 89 C1 48 83 C1 10 "
    "C6 40 10 01 48 89 4F 08 48 89 47 10 48 8D 05 ? ? ? ? 48 89 07 C6 47 18 00"_sig,
    void*
) {
    void* result = origin();
    gContentLog  = this;
    return result;
}

// Every way of building an expression from text ends up here.
LL_TYPE_INSTANCE_HOOK(
    ParseHook,
    HookPriority::Normal,
    ExpressionNode,
    static_cast<bool (ExpressionNode::*)(std::string_view, MolangParseConfig const&)>(&ExpressionNode::parse),
    bool,
    std::string_view         expression,
    MolangParseConfig const& config
) {
    collectLiterals(expression);
    return origin(expression, config);
}

// For a late load: the queries exist already, patch them where they are.
void patchRegisteredQueries() {
    auto& map = ExpressionNode::mQueryFunctionAccessors();
    for (auto& target : gTargets) {
        if (target.original) continue; // taken care of by the hook
        HashedString const key{target.name};
        for (auto& [name, function] : map) {
            if (name != key) continue;
            target.original     = *function.mAccessor;
            *function.mAccessor = target.make();
            logger().info("Replaced the accessor of {} in the query table", target.name);
        }
    }
}

void restoreRegisteredQueries() {
    auto& map = ExpressionNode::mQueryFunctionAccessors();
    for (auto& target : gTargets) {
        if (!target.original) continue;
        HashedString const key{target.name};
        for (auto& [name, function] : map) {
            if (name == key) *function.mAccessor = target.original;
        }
        target.original = nullptr;
    }
}

// Parses and runs an expression through the game's own Molang, so the whole path is exercised:
// parser -> query lookup -> our accessor.
void selfTest() {
    for (std::string const expression :
         {"q.log(1 + 2)",
          "q.log(math.sin(90) + math.pi)",
          "q.log('Hello World')",
          "q.debug_output(q.log(5) + 1)",
          "t.x = 4; return q.log(t.x * 2);"}) {
        auto const before = gCallCount.load();
        try {
            ExpressionNode node{expression, MolangVersion::Latest};
            RenderParams   params{};
            float          constant   = 0.0f;
            bool           isConstant = false;
            auto const&    value      = eval(node, params, constant, isConstant);
            logger().info(
                "Self test: \"{}\" returned {}, accessor calls: {}",
                expression,
                isConstant ? fmt::format("{} (folded to a constant)", constant) : describe(value),
                gCallCount.load() - before
            );
            logger().flush(); // so a test that hangs or crashes shows which one it was
        } catch (std::exception const& e) {
            logger().error("Self test \"{}\" failed: {}", expression, e.what());
        } catch (...) {
            logger().error("Self test \"{}\" failed with an unknown exception", expression);
        }
    }
    logger().flush();
}

} // namespace

QLog& QLog::getInstance() {
    static QLog instance;
    return instance;
}

bool QLog::load() {
    auto path = getSelf().getConfigDir() / "config.json";
    try {
        if (!ll::config::loadConfig(mConfig, path)) ll::config::saveConfig(mConfig, path);
    } catch (std::exception const& e) {
        getSelf().getLogger().error("Config load failed, using defaults: {}", e.what());
        mConfig = {};
    }
    // Only the hook here. load() runs from LeviLamina's DllMain, before the game's static
    // initializers: ExpressionNode::mQueryFunctionAccessors is still zeroed memory at this point
    // and walking it crashes. The table is looked at in enable(), once the game is up.
    RegisterQueryFunctionHook::hook();
    ParseHook::hook();
    if (ContentLogCtorHook::hook() != 0) {
        getSelf().getLogger().warn("ContentLog constructor not found: q.log will not reach the content log");
    }
    return true;
}

bool QLog::enable() {
    patchRegisteredQueries();
    gActive = true;
    for (auto& target : gTargets) {
        if (!target.original) getSelf().getLogger().warn("{} was never registered by the game", target.name);
    }
    if (ContentLog* contentLog = gContentLog.load()) {
        gGetScope = findGetScope();
        getSelf().getLogger().info(
            "ContentLog found, enabled: {}, scope lookup: {}",
            static_cast<bool>(contentLog->mEnabled),
            gGetScope ? "ok" : "not found"
        );
    } else {
        getSelf().getLogger().warn("ContentLog was not found: logging to the LeviLamina log only");
    }
    if (mConfig.selfTest) selfTest();
    return true;
}

bool QLog::disable() {
    gActive     = false;
    gContentLog = nullptr; // the game is shutting down and its ContentLog goes away
    // The accessors stay in place; with gActive off they behave like the game's stubs.
    return true;
}

bool QLog::unload() {
    ContentLogCtorHook::unhook();
    ParseHook::unhook();
    RegisterQueryFunctionHook::unhook();
    restoreRegisteredQueries();
    return true;
}

} // namespace q_log

LL_REGISTER_MOD(q_log::QLog, q_log::QLog::getInstance());
