#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "app/runtime_controller.h"

#include <windows.h>

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

#include "counter/id_catalog.h"
#include "game/counter_adapter.h"

namespace jcc::app {
namespace {

std::string hexU64(uint64_t v) {
    static const char* kHex = "0123456789ABCDEF";
    char buf[16];
    for (int i = 15; i >= 0; --i) {
        buf[i] = kHex[v & 0xFULL];
        v >>= 4;
    }
    size_t first = 0;
    while (first < 15 && buf[first] == '0') ++first;
    return std::string(buf + first, 16 - first);
}

uint64_t computeBackoffDelayMs(int consecutiveFailures, uint64_t baseMs) noexcept {
    const uint64_t base = std::max<uint64_t>(1, baseMs);
    const int shift = std::min(std::max(consecutiveFailures, 1), 4);
    uint64_t scaled = base;
    for (int i = 0; i < shift; ++i) {
        if (scaled > 5000ULL / 2ULL) {
            scaled = 5000ULL;
            break;
        }
        scaled *= 2ULL;
    }
    return std::min<uint64_t>(5000ULL, scaled);
}

struct PureDecisionResult {
    pick::BuyDecision decision;
    counter::PoolEstimate estimate;
    bool hasEstimate = false;
};

PureDecisionResult runPurePicker(const game::GameSnapshot& snap,
                                 const counter::Pool& poolModel,
                                 const AppConfig& cfg,
                                 int actionsThisStage) {
    // Evaluate at the snapshot's own monotonic capture timestamp so offline replay is wall-clock
    // independent and live ticks never trip maxAgeMs on clock-domain mismatches. Freshness is already
    // gated by snap.validForRead && !snap.stale above.
    const int64_t evalNow = static_cast<int64_t>(snap.capturedAtMs);

    counter::Pool wp = poolModel;
    jcc::game::applySnapshotToPoolCounts(snap, wp);
    if (snap.level >= 1) wp.setLevel(snap.level);

    static const counter::IdCatalog kEmptyCatalog;
    counter::Snapshot cs = jcc::game::toCounterSnapshot(snap, kEmptyCatalog, true);
    wp.recount(cs, evalNow);
    counter::PoolEstimate pe = wp.buildPoolEstimate(snap.localSeq, evalNow);

    pick::Picker picker(wp);
    pick::Config pc;
    pc.wishlist = cfg.wishlist;
    pc.goldFloor = cfg.goldFloor;
    pc.targetStar = cfg.targetStar;
    pc.maxAgeMs = static_cast<int64_t>(snap.ttlMs != 0 ? snap.ttlMs : 500ULL);
    picker.setConfig(pc);

    pick::PickContext ctx = RuntimeController::makePickContext(snap, evalNow);
    ctx.actionsThisStage = actionsThisStage;
    ctx.nowMonoMs = evalNow;

    PureDecisionResult out;
    out.decision = picker.evaluate(ctx);
    out.estimate = std::move(pe);
    out.hasEstimate = true;
    return out;
}

std::string formatAdviceSummary(const game::GameSnapshot& snap,
                                const pick::BuyDecision& bd,
                                const counter::PoolEstimate& pe,
                                bool hasEstimate) {
    if (!bd.buy) {
        return "[Advise 建议-不自动执行] 暂不买（" + bd.detailCode + "）";
    }

    int64_t chosenPoolKey = 0;
    for (const auto& s : snap.shop) {
        const int pos = (s.iPos >= 0) ? s.iPos : s.index;
        if (pos == bd.slotIndex) {
            chosenPoolKey = s.poolKey;
            break;
        }
    }

    std::string text = "[Advise 建议-不自动执行] 买槽 " + std::to_string(bd.slotIndex) +
                       "（价格 " + std::to_string(bd.expectedCost) + "）";
    if (chosenPoolKey > 0) {
        text += " poolKey=" + std::to_string(chosenPoolKey);
        if (hasEstimate) {
            const auto it = pe.byChampion.find(chosenPoolKey);
            if (it != pe.byChampion.end()) {
                text += " 池剩余区间 [" + std::to_string(it->second.remainingCopies.lower) + "," +
                        std::to_string(it->second.remainingCopies.upper) + "]";
            }
        }
    }
    text += " offerToken=0x" + hexU64(bd.offerToken);
    if (!snap.validForAuto) {
        text += "（只读降级建议，需人工核对画面后自行操作）";
    }
    return text;
}

template <typename ImplT>
void pauseWithReason(ImplT& im, const std::string& reason) {
    im.state = AppState::Paused;
    im.lastReason = reason;
    im.latestAdvice.reset();
    im.latestAdviceSummary.clear();
}

template <typename ImplT>
bool performValidatingBind(ImplT& im,
                           AppState successState,
                           const char* okReason,
                           const char* failReason) {
    uint32_t configuredPid = 0;
    std::wstring imageName;
    {
        std::lock_guard<std::mutex> lk(im.mtx);
        if (im.state == AppState::Stopping) return false;
        configuredPid = im.cfg.targetPid;
        imageName = im.cfg.processImageName;
    }

    uint32_t pid = configuredPid;
    if (pid == 0 && im.src.isBound()) pid = im.src.pid();
    if (pid == 0) pid = im.backend.findProcess(imageName.c_str());

    if (pid == 0) {
        std::lock_guard<std::mutex> lk(im.mtx);
        if (im.state == AppState::Stopping) return false;
        im.state = AppState::Paused;
        im.lastReason = "target process not found";
        im.lastErrorStr = "target process not found";
        im.nextDelay = computeBackoffDelayMs(std::max(1, im.consecutiveFailures + 1), im.cfg.pollIntervalMs);
        im.latestAdvice.reset();
        im.latestAdviceSummary.clear();
        return false;
    }

    const bool ok = im.src.bindProcess(pid, 0);

    std::lock_guard<std::mutex> lk(im.mtx);
    if (im.state == AppState::Stopping) return false;
    if (im.panicAtomic.load(std::memory_order_acquire)) {
        im.state = AppState::Paused;
        im.lastReason = "panic during validating";
        im.latestAdvice.reset();
        im.latestAdviceSummary.clear();
        return false;
    }

    if (ok) {
        im.boundPid = pid;
        im.lastProcessEpoch = im.src.processEpoch();
        im.lastSceneEpoch = im.src.sceneEpoch();
        im.consecutiveFailures = 0;
        im.nextDelay = im.cfg.pollIntervalMs;
        im.lastErrorStr.clear();
        im.state = successState;
        im.lastReason = okReason;
        return true;
    }

    im.state = AppState::Paused;
    im.lastReason = failReason;
    im.lastErrorStr = im.src.lastError();
    if (im.lastErrorStr.empty()) im.lastErrorStr = failReason;
    im.nextDelay = computeBackoffDelayMs(std::max(1, im.consecutiveFailures + 1), im.cfg.pollIntervalMs);
    im.latestAdvice.reset();
    im.latestAdviceSummary.clear();
    return false;
}

} // namespace

const char* appStateName(AppState s) noexcept {
    switch (s) {
        case AppState::Detached: return "Detached";
        case AppState::DriverValidated: return "DriverValidated";
        case AppState::Validating: return "Validating";
        case AppState::ReadOnly: return "ReadOnly";
        case AppState::Advising: return "Advising";
        case AppState::AssistArmed: return "AssistArmed";
        case AppState::AutoArmed: return "AutoArmed";
        case AppState::Paused: return "Paused";
        case AppState::Stopping: return "Stopping";
    }
    return "Unknown";
}

struct RuntimeController::Impl {
    game::ISnapshotSource& src;
    drv::IReadBackend& backend;
    AppConfig cfg;
    mutable std::mutex mtx;
    std::atomic<bool> panicAtomic{false};
    void* eventHandle = nullptr; // guarded by mtx

    AppState state = AppState::Detached;
    bool hasPoolModel = false;
    counter::Pool poolModel;
    std::shared_ptr<const game::GameSnapshot> lastPublished;

    int consecutiveFailures = 0;
    uint64_t ticks = 0;
    uint64_t lastProcessEpoch = 0;
    uint64_t lastSceneEpoch = 0;
    bool panicSeenForPause = false;
    std::string lastReason;
    std::string lastErrorStr;
    uint64_t leaseRemSec = 0;
    bool leaseWarn = false;
    uint64_t nextDelay = 200;

    std::optional<pick::BuyDecision> latestAdvice;
    std::string latestAdviceSummary;

    int trackedStageActions = 0;
    int64_t trackedStageKey = 0;
    bool hasStageKey = false;
    uint64_t trackedSceneEpoch = 0;
    bool hasTrackedSceneEpoch = false;
    uint32_t boundPid = 0;

    Impl(game::ISnapshotSource& s, drv::IReadBackend& b, AppConfig c)
        : src(s), backend(b), cfg(std::move(c)) {
        poolModel = cfg.pool;
        hasPoolModel = true;
        nextDelay = cfg.pollIntervalMs;
        lastReason = "initial Detached";
    }
};

RuntimeController::RuntimeController(game::ISnapshotSource& source,
                                     drv::IReadBackend& backend,
                                     AppConfig config)
    : impl_(std::make_unique<Impl>(source, backend, std::move(config))) {}

RuntimeController::~RuntimeController() = default;

void RuntimeController::setPoolModel(const counter::Pool& pool) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->poolModel = pool; // Pool copy ctor deep-copies Impl
    impl_->hasPoolModel = true;
}

void RuntimeController::setWishlist(std::vector<int32_t> poolKeys, int goldFloor, int targetStar) {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->cfg.wishlist = std::move(poolKeys);
    impl_->cfg.goldFloor = goldFloor;
    impl_->cfg.targetStar = targetStar;
}

bool RuntimeController::start() {
    AppState targetState = AppState::ReadOnly;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        if (impl_->state == AppState::Stopping) return false;
        const bool activeOrValidating =
            impl_->state == AppState::ReadOnly || impl_->state == AppState::Advising ||
            impl_->state == AppState::Validating || impl_->state == AppState::DriverValidated;
        if (activeOrValidating && !impl_->panicAtomic.load(std::memory_order_acquire)) {
            return true;
        }
        impl_->panicAtomic.store(false, std::memory_order_release);
        impl_->consecutiveFailures = 0;
        impl_->state = AppState::DriverValidated;
        impl_->lastReason = "start: backend validated step";
        impl_->state = AppState::Validating;
        impl_->lastReason = "start: validating bindProcess";
        targetState = impl_->cfg.enableAdvise ? AppState::Advising : AppState::ReadOnly;
    }

    // bindProcess may take seconds on real attach (class cache / FieldInfo load). Run it strictly
    // outside mtx so panic() and concurrent state() observers never block or deadlock.
    return performValidatingBind(*impl_, targetState, "bind validated", "Validating bindProcess failed");
}

std::shared_ptr<const game::GameSnapshot> RuntimeController::tick() {
    bool needStart = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        ++impl_->ticks;
        if (impl_->state == AppState::Stopping) return impl_->lastPublished;

        if (impl_->panicAtomic.load(std::memory_order_acquire)) {
            if (impl_->state != AppState::Paused) {
                impl_->state = AppState::Paused;
                impl_->lastReason = "panic activated";
            }
            impl_->panicSeenForPause = true;
            impl_->latestAdvice.reset();
            impl_->latestAdviceSummary.clear();
            return impl_->lastPublished;
        }

        if (impl_->state == AppState::Paused) {
            // Paused never polls the game source and keeps current backoff / next delay.
            return impl_->lastPublished;
        }

        needStart = (impl_->state == AppState::Detached);
    }

    if (needStart) {
        if (!start()) {
            std::lock_guard<std::mutex> lk(impl_->mtx);
            return impl_->lastPublished;
        }
    }

    // Lease / driver health gate outside mtx.
    const drv::LeaseStatus ls = impl_->backend.leaseStatus();
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        if (impl_->state == AppState::Stopping) return impl_->lastPublished;
        if (impl_->panicAtomic.load(std::memory_order_acquire)) {
            pauseWithReason(*impl_, "panic before lease/poll");
            return impl_->lastPublished;
        }
        if (ls.queried) {
            impl_->leaseRemSec = ls.remainingSeconds;
            impl_->leaseWarn = (impl_->cfg.leaseWarnSeconds > 0 &&
                                ls.remainingSeconds <= impl_->cfg.leaseWarnSeconds);
        }
        if (!ls.queried) {
            pauseWithReason(*impl_, "driver lease status unavailable");
            return impl_->lastPublished;
        }
        if (ls.driverInitialized && (!ls.connected || !ls.memReady)) {
            pauseWithReason(*impl_, "driver disconnected or memory not ready");
            return impl_->lastPublished;
        }
        if (ls.driverInitialized && impl_->cfg.leaseStopSeconds > 0 &&
            ls.remainingSeconds <= impl_->cfg.leaseStopSeconds) {
            pauseWithReason(*impl_, "lease near expiry");
            return impl_->lastPublished;
        }
        if (!ls.driverInitialized) {
            pauseWithReason(*impl_, "driver not initialized");
            return impl_->lastPublished;
        }
        if (impl_->state == AppState::Paused) {
            return impl_->lastPublished;
        }
    }

    // Source poll strictly outside mtx.
    game::GameSnapshot snap = impl_->src.poll();
    const uint64_t srcProcEpoch = impl_->src.processEpoch();
    const uint64_t srcSceneEpoch = impl_->src.sceneEpoch();
    const std::string srcLastError = impl_->src.lastError();

    counter::Pool poolCopy;
    AppConfig cfgCopy;
    int stageActions = 0;
    std::shared_ptr<const game::GameSnapshot> pub;
    AppState desiredState = AppState::ReadOnly;

    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        if (impl_->state == AppState::Stopping) return impl_->lastPublished;
        if (impl_->panicAtomic.load(std::memory_order_acquire)) {
            pauseWithReason(*impl_, "panic during poll");
            impl_->panicSeenForPause = true;
            return impl_->lastPublished;
        }
        if (impl_->state == AppState::Paused) {
            return impl_->lastPublished;
        }

        if (snap.validForRead && !snap.stale) {
            if (!impl_->hasTrackedSceneEpoch || impl_->trackedSceneEpoch != snap.sceneEpoch) {
                impl_->trackedSceneEpoch = snap.sceneEpoch;
                impl_->hasTrackedSceneEpoch = true;
                impl_->trackedStageActions = 0;
                impl_->trackedStageKey = snap.turnState;
                impl_->hasStageKey = true;
            } else if (!impl_->hasStageKey || impl_->trackedStageKey != snap.turnState) {
                impl_->trackedStageActions = 0;
                impl_->trackedStageKey = snap.turnState;
                impl_->hasStageKey = true;
            }

            impl_->lastProcessEpoch = snap.processEpoch;
            impl_->lastSceneEpoch = snap.sceneEpoch;
            impl_->consecutiveFailures = 0;
            impl_->nextDelay = impl_->cfg.pollIntervalMs;
            impl_->lastErrorStr.clear();

            pub = std::make_shared<game::GameSnapshot>(snap);
            impl_->lastPublished = pub; // immutable copy; never mutated in place

            desiredState = impl_->cfg.enableAdvise ? AppState::Advising : AppState::ReadOnly;
            if (impl_->state != desiredState) {
                impl_->lastReason = (desiredState == AppState::Advising)
                                        ? "snapshot published: ReadOnly -> Advising (advise text only)"
                                        : "snapshot published: ReadOnly";
                impl_->state = desiredState;
            }
            poolCopy = impl_->poolModel;
            cfgCopy = impl_->cfg;
            stageActions = impl_->trackedStageActions;
        } else {
            ++impl_->consecutiveFailures;
            impl_->lastProcessEpoch = srcProcEpoch != 0 ? srcProcEpoch : snap.processEpoch;
            impl_->lastSceneEpoch = srcSceneEpoch != 0 ? srcSceneEpoch : snap.sceneEpoch;
            impl_->nextDelay = computeBackoffDelayMs(impl_->consecutiveFailures, impl_->cfg.pollIntervalMs);
            impl_->lastErrorStr = !srcLastError.empty()
                                      ? srcLastError
                                      : (snap.staleReason.empty()
                                             ? std::string("snapshot invalid or stale")
                                             : snap.staleReason);
            // Keep lastPublished untouched: callers use isFresh(now) to tell the retained snapshot is stale.
            if (impl_->cfg.maxConsecutiveFailures > 0 &&
                impl_->consecutiveFailures >= impl_->cfg.maxConsecutiveFailures) {
                impl_->state = AppState::Paused;
                impl_->lastReason = "consecutive read failures exceeded limit";
                impl_->latestAdvice.reset();
                impl_->latestAdviceSummary.clear();
            }
            return impl_->lastPublished;
        }
    }

    // Pure Pool/Picker computation outside mtx.
    std::optional<pick::BuyDecision> newAdvice;
    std::string newSummary;
    if (!cfgCopy.enableAdvise) {
        newSummary = "ReadOnly 模式（Advise 未开启）";
    } else if (cfgCopy.requireValidForAutoForAdvice && !snap.validForAuto) {
        newSummary = "[Advise] 快照未满足 validForAuto 前置（只读降级展示），暂不给出买牌建议";
    } else {
        PureDecisionResult r = runPurePicker(snap, poolCopy, cfgCopy, stageActions);
        newSummary = formatAdviceSummary(snap, r.decision, r.estimate, r.hasEstimate);
        newAdvice = std::move(r.decision);
    }

    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        if (impl_->state == AppState::Stopping) return impl_->lastPublished;
        if (impl_->panicAtomic.load(std::memory_order_acquire)) {
            pauseWithReason(*impl_, "panic before publishing advice");
            impl_->panicSeenForPause = true;
            return impl_->lastPublished;
        }
        if (impl_->lastPublished == pub) {
            impl_->latestAdvice = std::move(newAdvice);
            impl_->latestAdviceSummary = std::move(newSummary);
            impl_->state = desiredState;
        }
        return impl_->lastPublished;
    }
}

void RuntimeController::panic(const char* reason, void* win32EventHandle) {
    // Lock-free fast path FIRST: never acquire mtx before flagging panic.
    impl_->panicAtomic.store(true, std::memory_order_release);

    if (win32EventHandle != nullptr) {
        ::SetEvent(static_cast<HANDLE>(win32EventHandle));
    }

    void* handleToSignal = win32EventHandle;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        if (win32EventHandle != nullptr) impl_->eventHandle = win32EventHandle;
        try {
            impl_->lastReason = reason != nullptr ? reason : "panic";
        } catch (...) {
        }
        impl_->latestAdvice.reset();
        impl_->latestAdviceSummary.clear();
        if (handleToSignal == nullptr) handleToSignal = impl_->eventHandle;
    }

    if (handleToSignal != nullptr) {
        ::SetEvent(static_cast<HANDLE>(handleToSignal));
    }
}

bool RuntimeController::panicActive() const noexcept {
    return impl_->panicAtomic.load(std::memory_order_acquire);
}

bool RuntimeController::isActionAllowed() const noexcept {
    return false;
}

void RuntimeController::resumeFromPause() {
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        if (impl_->state == AppState::Stopping) return;
        if (impl_->state != AppState::Paused &&
            !impl_->panicAtomic.load(std::memory_order_acquire)) {
            return; // no-op outside pause/panic
        }
        impl_->panicAtomic.store(false, std::memory_order_release);
        impl_->consecutiveFailures = 0;
        impl_->state = AppState::Validating;
        impl_->lastReason = "resume: re-validating (never straight to Armed)";
    }

    // Resume always lands in ReadOnly after validation; a subsequent valid tick() may enter Advising.
    performValidatingBind(*impl_, AppState::ReadOnly, "resume bind validated (ReadOnly)",
                          "resume validation failed");
}

void RuntimeController::stop() {
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        impl_->state = AppState::Stopping;
        impl_->lastReason = "stopping";
    }

    impl_->src.unbind(); // outside mtx

    std::lock_guard<std::mutex> lk(impl_->mtx);
    impl_->state = AppState::Detached;
    impl_->latestAdvice.reset();
    impl_->latestAdviceSummary.clear();
    impl_->lastPublished.reset();
    impl_->panicAtomic.store(false, std::memory_order_release);
    impl_->consecutiveFailures = 0;
    impl_->nextDelay = impl_->cfg.pollIntervalMs;
    impl_->hasTrackedSceneEpoch = false;
    impl_->hasStageKey = false;
    impl_->trackedStageActions = 0;
}

AppState RuntimeController::state() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->state;
}

ControllerStatus RuntimeController::status() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    ControllerStatus st;
    st.state = impl_->state;
    st.stateName = appStateName(impl_->state);
    st.processEpoch = impl_->lastProcessEpoch;
    st.sceneEpoch = impl_->lastSceneEpoch;
    st.localSeq = impl_->lastPublished ? impl_->lastPublished->localSeq : 0;
    st.ticks = impl_->ticks;
    st.consecutiveFailures = impl_->consecutiveFailures;
    st.nextDelayMs = impl_->nextDelay;
    st.panicActive = impl_->panicAtomic.load(std::memory_order_acquire);
    st.leaseWarning = impl_->leaseWarn;
    st.leaseRemainingSeconds = impl_->leaseRemSec;
    st.lastTransitionReason = impl_->lastReason;
    st.lastError = impl_->lastErrorStr;
    st.latestAdvice = impl_->latestAdvice;
    st.latestAdviceSummary = impl_->latestAdviceSummary;
    return st;
}

std::shared_ptr<const game::GameSnapshot> RuntimeController::latestSnapshot() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->lastPublished;
}

uint64_t RuntimeController::nextDelayMs() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
    return impl_->nextDelay;
}

pick::PickContext RuntimeController::makePickContext(const game::GameSnapshot& snap,
                                                     int64_t nowMonoMs) {
    pick::PickContext ctx;
    ctx.shopSlots.reserve(snap.shop.size());
    for (const auto& s : snap.shop) {
        pick::PickShopSlot ps;
        ps.slotIndex = (s.iPos >= 0) ? s.iPos : s.index;
        if (s.definitionId >= std::numeric_limits<int32_t>::min() &&
            s.definitionId <= std::numeric_limits<int32_t>::max()) {
            ps.definitionId = static_cast<int32_t>(s.definitionId);
        } else {
            ps.definitionId = 0;
        }
        ps.poolKey = s.poolKey;
        ps.star = s.star > 0 ? s.star : 1;
        ps.shopCost = (s.cost >= 0) ? std::optional<int>(s.cost) : std::nullopt;
        if (s.sold) {
            ps.availability = pick::SlotAvailability::Sold;
        } else if (!s.occupied || s.definitionId == 0) {
            ps.availability = pick::SlotAvailability::Empty;
        } else {
            ps.availability = pick::SlotAvailability::Available;
        }
        ps.offerToken = s.offerToken;
        ctx.shopSlots.push_back(ps);
    }

    // Lock unknown is mapped to false here (default policy is AllowBuyDoNotAutoUnlock, never unlocks).
    ctx.shopLocked = snap.shopLockKnown ? snap.shopLocked : false;
    ctx.gold = snap.gold >= 0 ? snap.gold : 0;

    ctx.benchCapacity = snap.benchCapacity > 0 ? snap.benchCapacity : 9;
    int benchCount = 0;
    for (const auto& u : snap.units) {
        if (!u.isMirror && u.ownerChairId == snap.mySeatId && u.onBench) ++benchCount;
    }
    ctx.benchFree = (snap.benchCapacity > 0) ? std::max(0, ctx.benchCapacity - benchCount) : 9;

    for (const auto& u : snap.units) {
        if (u.isMirror || u.ownerChairId != snap.mySeatId) continue;
        pick::OwnedUnit ou;
        ou.poolKey = u.poolKey;
        ou.star = u.star > 0 ? u.star : 1;
        ou.instanceUid = u.instanceUid;
        ou.lockedForMerge = u.lockedForMerge;
        if (u.onBench) {
            ctx.benchUnits.push_back(ou);
        } else {
            ctx.boardUnits.push_back(ou);
        }
    }

    ctx.actionsThisStage = 0;
    ctx.stageKey = snap.turnState;
    ctx.snapshotSeq = snap.localSeq;
    ctx.capturedAtMs = static_cast<int64_t>(snap.capturedAtMs);
    ctx.nowMonoMs = nowMonoMs;
    ctx.randomSeed = 0;
    return ctx;
}

std::vector<std::optional<pick::BuyDecision>> RuntimeController::replayAdvice(
    const std::vector<game::GameSnapshot>& seq) const {
    counter::Pool poolCopy;
    AppConfig cfgCopy;
    {
        std::lock_guard<std::mutex> lk(impl_->mtx);
        poolCopy = impl_->poolModel;
        cfgCopy = impl_->cfg;
    }

    std::vector<std::optional<pick::BuyDecision>> out;
    out.reserve(seq.size());

    uint64_t lastScene = 0;
    bool hasScene = false;
    int64_t lastStageKey = 0;
    bool hasStageKey = false;
    int stageActions = 0;

    for (const auto& snap : seq) {
        if (!snap.validForRead || snap.stale) {
            out.emplace_back(std::nullopt);
            continue;
        }
        if (!hasScene || lastScene != snap.sceneEpoch) {
            hasScene = true;
            lastScene = snap.sceneEpoch;
            stageActions = 0;
            lastStageKey = snap.turnState;
            hasStageKey = true;
        } else if (!hasStageKey || lastStageKey != snap.turnState) {
            stageActions = 0;
            lastStageKey = snap.turnState;
            hasStageKey = true;
        }

        PureDecisionResult r = runPurePicker(snap, poolCopy, cfgCopy, stageActions);
        out.push_back(r.decision);
    }
    return out;
}

} // namespace jcc::app
