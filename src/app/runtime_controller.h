// Observe / Advise application state machine (docs/00 section 5, ADR-013/014).
// NO input backend, NO game writes: highest daily mode is Advising (pure advice text from Picker).
// Panic path is an independent atomic flag + optional Win32 event handle that never waits on read locks.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "auto/picker.h"
#include "counter/pool.h"
#include "drv/read_backend.h"
#include "game/snapshot_types.h"

namespace jcc::app {

enum class AppState {
    Detached,
    DriverValidated,
    Validating,
    ReadOnly,
    Advising,
    AssistArmed, // enum completeness only: RuntimeController never enters Assist/Auto in this build
    AutoArmed,
    Paused,
    Stopping,
};

const char* appStateName(AppState s) noexcept;

struct AppConfig {
    uint32_t targetPid = 0; // 0 = discover via backend->findProcess(processImageName) in tick/attach step
    std::wstring processImageName = L"jkchess_hd.exe";
    uint64_t pollIntervalMs = 200;
    int maxConsecutiveFailures = 5;
    uint64_t leaseWarnSeconds = 1800;      // warning below this remaining seconds
    uint64_t leaseStopSeconds = 60;        // pause (never input) when remaining seconds <= this or disconnected
    bool enableAdvise = true;
    bool requireValidForAutoForAdvice = false; // false: Advise may use validForRead snapshot (marked degraded in text)
    std::vector<int32_t> wishlist;         // poolKeys for advise
    int goldFloor = 0;
    int targetStar = 3;
    counter::Pool pool;                    // preconfigured ruleset/IdCatalog pool (use setPoolModel to supply)
};

struct ControllerStatus {
    AppState state = AppState::Detached;
    std::string stateName;
    uint64_t processEpoch = 0;
    uint64_t sceneEpoch = 0;
    uint64_t localSeq = 0;
    uint64_t ticks = 0;
    int consecutiveFailures = 0;
    uint64_t nextDelayMs = 200;
    bool panicActive = false;
    bool leaseWarning = false;
    uint64_t leaseRemainingSeconds = 0;
    std::string lastTransitionReason;
    std::string lastError;
    std::optional<pick::BuyDecision> latestAdvice; // best single-slot buy advice from last published snapshot
    std::string latestAdviceSummary;               // human-readable Chinese summary for CLI
};

class RuntimeController {
public:
    RuntimeController(game::ISnapshotSource& source, drv::IReadBackend& backend, AppConfig config = {});
    ~RuntimeController();
    RuntimeController(const RuntimeController&) = delete;
    RuntimeController& operator=(const RuntimeController&) = delete;

    // Offline/configured model injection (Pool already loadFromCatalog'd, or empty Pool).
    void setPoolModel(const counter::Pool& pool);
    void setWishlist(std::vector<int32_t> poolKeys, int goldFloor = 0, int targetStar = 3);

    // Starts from Detached/DriverValidated -> Validating -> bindProcess -> ReadOnly/Advising (or Paused).
    // Safe to call once; tick() drives subsequent states.
    bool start();
    // One state-machine step: reads source.poll() outside lock, publishes immutable snapshot, computes
    // pure Pool/Picker advice, updates state/backoff. Returns latest published snapshot (may be null).
    std::shared_ptr<const game::GameSnapshot> tick();

    // Lock-free panic: sets atomic panic flag and triggers optional Win32 event handle (passed as void*
    // so header stays windows.h-free). Never blocks on game read mutex. Pauses on next tick AND immediately
    // exposes panicActive()=true and isActionAllowed()=false.
    void panic(const char* reason, void* win32EventHandle = nullptr);
    bool panicActive() const noexcept;
    bool isActionAllowed() const noexcept; // ALWAYS false in this build (no input modules wired; Assist/Auto disabled)

    // Explicit user-controlled resume: requires clearing panic; goes through Validating (never straight to Armed).
    void resumeFromPause();
    void stop(); // -> Stopping -> unbind -> Detached

    AppState state() const;
    ControllerStatus status() const;
    std::shared_ptr<const game::GameSnapshot> latestSnapshot() const;
    uint64_t nextDelayMs() const; // pollIntervalMs with exponential backoff on failures (capped 5000ms)

    // Pure helper: builds PickContext from immutable GameSnapshot (maps shop slots, owned board/bench units,
    // economy, timestamps, snapshotSeq; shopLock from snapshot when known). Used by tick and tests.
    static pick::PickContext makePickContext(const game::GameSnapshot& snap, int64_t nowMonoMs);

    // Pure replay helper: runs Pool/Picker over an ordered sequence of snapshots (no driver access).
    // Returns vector of best advice per snapshot where source snapshot validForRead (nullopt entry otherwise).
    std::vector<std::optional<pick::BuyDecision>> replayAdvice(const std::vector<game::GameSnapshot>& seq) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace jcc::app
