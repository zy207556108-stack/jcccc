// Offline unit tests for app::RuntimeController (ADR-001/013/014).
// Uses MockReadBackend + scripted FakeSource only: never connects to resident host or game.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "app/runtime_controller.h"
#include "mock_read_backend.h"

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* msg) {
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", msg);
    }
}

bool isArmedState(jcc::app::AppState s) {
    return s == jcc::app::AppState::AssistArmed || s == jcc::app::AppState::AutoArmed;
}

class FakeSource final : public jcc::game::ISnapshotSource {
public:
    std::deque<jcc::game::GameSnapshot> queue;
    jcc::game::GameSnapshot fallback{};
    bool fallbackSet = false;

    int pollCalls = 0;
    int bindCalls = 0;
    int unbindCalls = 0;
    bool bindShouldSucceed = true;
    uint32_t lastBindPid = 0;
    uint32_t lastExpectedPidSeenInBind = 0;

    std::function<void()> bindHook;
    std::function<void()> unbindHook;

    bool bound_ = false;
    uint32_t pid_ = 0;
    uint64_t sceneEp = 0;
    uint64_t procEp = 3;
    std::string lastErr = "fake initial";

    bool bindProcess(uint32_t pid, uint64_t) override {
        ++bindCalls;
        lastBindPid = pid;
        if (bindHook) bindHook();
        if (!bindShouldSucceed) {
            bound_ = false;
            lastErr = "fake bindProcess rejected";
            return false;
        }
        bound_ = true;
        pid_ = pid;
        return true;
    }

    void unbind() override {
        ++unbindCalls;
        if (unbindHook) unbindHook();
        bound_ = false;
    }

    bool isBound() const override { return bound_; }
    uint32_t pid() const override { return pid_; }

    jcc::game::GameSnapshot poll() override {
        ++pollCalls;
        jcc::game::GameSnapshot s;
        if (!queue.empty()) {
            s = queue.front();
            queue.pop_front();
        } else if (fallbackSet) {
            s = fallback;
        } else {
            s = jcc::game::GameSnapshot{};
        }
        sceneEp = s.sceneEpoch;
        procEp = s.processEpoch;
        if (!s.validForRead || s.stale) {
            lastErr = s.staleReason.empty() ? "fake invalid/stale snapshot" : s.staleReason;
        }
        return s;
    }

    uint64_t sceneEpoch() const override { return sceneEp; }
    uint64_t processEpoch() const override { return procEp; }
    const std::string& lastError() const override { return lastErr; }
};

jcc::counter::Pool makeTestPool() {
    jcc::counter::Pool pool;
    jcc::counter::Champion c1;
    c1.id = 101; c1.tier = 1; c1.pool = 30; c1.name = "A"; c1.shopPrice = 1; c1.sellGold = 1;
    jcc::counter::Champion c2;
    c2.id = 201; c2.tier = 2; c2.pool = 25; c2.name = "B"; c2.shopPrice = 2; c2.sellGold = 2;
    pool.setChampions({c1, c2});

    std::map<int, jcc::counter::StarRule> sr;
    sr[1] = jcc::counter::StarRule{1, 3, int64_t{1}, true};
    sr[2] = jcc::counter::StarRule{2, 3, int64_t{3}, true};
    sr[3] = jcc::counter::StarRule{3, 3, int64_t{9}, true};
    pool.setStarRules(sr);
    pool.setOddsRow(4, {0.55, 0.30, 0.15, 0.0, 0.0});
    pool.setLevel(4);
    return pool;
}

jcc::game::PoolNodeInfo makeNode(int key, int quality, int count, int initCount) {
    jcc::game::PoolNodeInfo pn;
    pn.mapKey = key;
    pn.confID = key;
    pn.quality = quality;
    pn.weight = 0;
    pn.count = count;
    pn.initCount = initCount;
    pn.poolKey = key;
    return pn;
}

jcc::game::ShopSlot makeShopSlot(int index, int iPos, int64_t defId, int64_t poolKey,
                                 int star, int cost, int leftCount, uint64_t offerToken) {
    jcc::game::ShopSlot s;
    s.index = index;
    s.iPos = iPos;
    s.occupied = true;
    s.sold = false;
    s.definitionId = defId;
    s.poolKey = poolKey;
    s.star = star;
    s.costTier = star > 0 ? 1 : 0;
    s.cost = cost;
    s.leftCount = leftCount;
    s.entityId = 5000 + index;
    s.bhAddr = 0x100000ULL + static_cast<uint64_t>(index) * 0x40ULL;
    s.offerToken = offerToken;
    return s;
}

jcc::game::GameSnapshot makeValidSnap(uint64_t localSeq, uint64_t sceneEp, int turnState = 3) {
    jcc::game::GameSnapshot s;
    s.localSeq = localSeq;
    s.processEpoch = 3;
    s.sceneEpoch = sceneEp;
    s.shopRevision = localSeq;
    s.capturedAtMs = 10000 + localSeq;
    s.captureDurationMs = 12;
    s.ttlMs = 500;
    s.stale = false;
    s.inMatch = true;
    s.validForRead = true;
    s.validForAuto = false;
    s.layoutVerified = true;
    s.pid = 7777;
    s.csoAddr = 0x7FF000100000ULL;
    s.csoClassName = "CSoGame";
    s.mySeatId = 2;
    s.turnState = turnState;
    s.phase = jcc::game::phaseFromTurnState(turnState);
    s.gold = 50;
    s.goldMirror = 50;
    s.level = 4;
    s.exp = 10;
    s.hp = 80;
    s.cryptoRemaindersOk = true;
    s.goldMirrorMatch = true;
    s.expMirrorMatch = true;
    s.lifeMirrorMatch = true;
    s.shopLocked = false;
    s.shopLockKnown = false;
    s.benchCapacity = 9;
    s.shop.push_back(makeShopSlot(0, 0, 101, 101, 1, 1, 20, 0xAAAA0001ULL));
    s.shop.push_back(makeShopSlot(1, 1, 201, 201, 1, 2, 20, 0xBBBB0002ULL));
    s.shopListSize = static_cast<int>(s.shop.size());
    s.poolNodes.push_back(makeNode(101, 1, 20, 30));
    s.poolNodes.push_back(makeNode(201, 2, 20, 25));

    jcc::game::UnitInstance u;
    u.instanceUid = 9001;
    u.definitionId = 101;
    u.poolKey = 101;
    u.star = 1;
    u.poolEligible = true;
    u.kind = jcc::game::UnitOccupancyKind::PoolChampion;
    u.ownerChairId = 2;
    u.onBench = true;
    s.units.push_back(u);
    return s;
}

jcc::app::AppConfig baseConfig() {
    jcc::app::AppConfig cfg;
    cfg.targetPid = 7777;
    cfg.pollIntervalMs = 200;
    cfg.maxConsecutiveFailures = 5;
    cfg.leaseWarnSeconds = 1800;
    cfg.leaseStopSeconds = 60;
    cfg.enableAdvise = true;
    cfg.requireValidForAutoForAdvice = false;
    cfg.pool = makeTestPool();
    return cfg;
}

void testStateNamesAndInitial() {
    using jcc::app::AppState;
    using jcc::app::appStateName;
    check(std::string(appStateName(AppState::Detached)) == "Detached", "name Detached");
    check(std::string(appStateName(AppState::DriverValidated)) == "DriverValidated", "name DriverValidated");
    check(std::string(appStateName(AppState::Validating)) == "Validating", "name Validating");
    check(std::string(appStateName(AppState::ReadOnly)) == "ReadOnly", "name ReadOnly");
    check(std::string(appStateName(AppState::Advising)) == "Advising", "name Advising");
    check(std::string(appStateName(AppState::AssistArmed)) == "AssistArmed", "name AssistArmed");
    check(std::string(appStateName(AppState::AutoArmed)) == "AutoArmed", "name AutoArmed");
    check(std::string(appStateName(AppState::Paused)) == "Paused", "name Paused");
    check(std::string(appStateName(AppState::Stopping)) == "Stopping", "name Stopping");

    FakeSource src;
    jcc::test::MockReadBackend be;
    be.open();
    jcc::app::RuntimeController ctrl(src, be, baseConfig());
    check(ctrl.state() == AppState::Detached, "initial state Detached");
    check(!ctrl.isActionAllowed(), "initial isActionAllowed false");
    check(!ctrl.panicActive(), "initial panicActive false");
    check(ctrl.latestSnapshot() == nullptr, "initial latestSnapshot null");
    check(ctrl.nextDelayMs() == 200, "initial nextDelayMs 200");
    check(!isArmedState(ctrl.state()), "initial never Armed");
    const auto st = ctrl.status();
    check(st.state == AppState::Detached && st.stateName == "Detached", "status initial fields");
    check(st.nextDelayMs == 200 && !st.panicActive && st.latestAdvice.has_value() == false, "status initial defaults");
}

void testStartAndBindValidating() {
    using jcc::app::AppState;
    {
        FakeSource src;
        jcc::test::MockReadBackend be;
        be.open();
        jcc::app::RuntimeController ctrl(src, be, baseConfig());
        std::vector<AppState> observedInBind;
        src.bindHook = [&]() { observedInBind.push_back(ctrl.state()); };

        check(ctrl.start(), "start() returns true");
        check(src.bindCalls == 1, "start bindCalls == 1");
        check(src.lastBindPid == 7777, "bind called with cfg.targetPid");
        check(ctrl.state() == AppState::Advising, "start lands in Advising when enableAdvise");
        check(ctrl.state() != AppState::AssistArmed && ctrl.state() != AppState::AutoArmed, "start never Armed");
        check(observedInBind.size() == 1 && observedInBind[0] == AppState::Validating,
              "bindProcess observed during Validating without deadlock");
        check(!ctrl.isActionAllowed(), "isActionAllowed false after start");
        check(ctrl.status().stateName == "Advising", "status stateName Advising");
        check(ctrl.status().processEpoch == 3, "status processEpoch synced from source after bind");
        check(ctrl.start(), "second start() idempotent true");
        check(src.bindCalls == 1, "second start() does not re-bind");
    }
    {
        FakeSource src;
        jcc::test::MockReadBackend be;
        be.open();
        auto cfg = baseConfig();
        cfg.enableAdvise = false;
        jcc::app::RuntimeController ctrl(src, be, cfg);
        check(ctrl.start(), "start ReadOnly config true");
        check(ctrl.state() == AppState::ReadOnly, "start enableAdvise=false -> ReadOnly");
        auto s = makeValidSnap(1, 10);
        src.fallback = s;
        src.fallbackSet = true;
        ctrl.setPoolModel(makeTestPool());
        ctrl.setWishlist({201}, 0, 3);
        auto pub = ctrl.tick();
        check(pub != nullptr && pub->localSeq == 1, "ReadOnly tick publishes snapshot");
        check(ctrl.state() == AppState::ReadOnly, "ReadOnly tick stays ReadOnly");
        check(!ctrl.status().latestAdvice.has_value(), "ReadOnly latestAdvice empty");
        check(ctrl.status().latestAdviceSummary == "ReadOnly 模式（Advise 未开启）", "ReadOnly summary text");
    }
    {
        // targetPid=0 -> fallback via backend.findProcess(processImageName)
        FakeSource src;
        jcc::test::MockReadBackend be;
        be.open();
        be.selfImageName = L"jkchess_hd.exe";
        auto cfg = baseConfig();
        cfg.targetPid = 0;
        jcc::app::RuntimeController ctrl(src, be, cfg);
        check(ctrl.start(), "start discovers pid via backend.findProcess");
        check(src.lastBindPid == be.identity_.pid, "discovered pid passed to bindProcess");
    }
    {
        // pid==0 -> Paused with target process not found
        FakeSource src;
        jcc::test::MockReadBackend be;
        be.open();
        be.selfImageName = L"other_process.exe";
        auto cfg = baseConfig();
        cfg.targetPid = 0;
        jcc::app::RuntimeController ctrl(src, be, cfg);
        check(!ctrl.start(), "start with missing target pid returns false");
        check(ctrl.state() == AppState::Paused, "start missing pid enters Paused");
        check(ctrl.status().lastTransitionReason == "target process not found", "missing pid reason");
        check(ctrl.nextDelayMs() > cfg.pollIntervalMs, "missing pid sets backoff delay");
    }
    {
        // bind failure -> Paused
        FakeSource src;
        src.bindShouldSucceed = false;
        jcc::test::MockReadBackend be;
        be.open();
        jcc::app::RuntimeController ctrl(src, be, baseConfig());
        check(!ctrl.start(), "start bind failure returns false");
        check(ctrl.state() == AppState::Paused, "bind failure enters Paused");
        check(ctrl.status().lastTransitionReason == "Validating bindProcess failed", "bind failure reason");
        check(!ctrl.status().lastError.empty(), "bind failure lastError populated");
    }
}

void testTickAdviceAndImmutability() {
    using jcc::app::AppState;
    FakeSource src;
    jcc::test::MockReadBackend be;
    be.open();
    jcc::app::RuntimeController ctrl(src, be, baseConfig());
    ctrl.setPoolModel(makeTestPool());
    ctrl.setWishlist({201, 101}, 0, 3);
    check(ctrl.start(), "advise start ok");

    src.fallback = makeValidSnap(11, 100, 3);
    src.fallbackSet = true;
    auto pub = ctrl.tick();
    check(pub != nullptr, "tick publishes non-null snapshot");
    check(pub && pub->localSeq == 11, "published localSeq matches source");
    check(ctrl.state() == AppState::Advising, "tick state Advising");
    const auto st = ctrl.status();
    check(st.latestAdvice.has_value(), "advice present when wishlist matches");
    check(st.latestAdvice && st.latestAdvice->buy, "advice buy==true for poolKey 201 slot");
    check(st.latestAdvice && st.latestAdvice->slotIndex == 1, "wishlist priority picks slot iPos=1 (201 before 101)");
    check(st.latestAdvice && st.latestAdvice->expectedCost == 2, "advice expectedCost == 2");
    check(st.latestAdvice && st.latestAdvice->offerToken == 0xBBBB0002ULL, "advice offerToken matches slot 1");
    check(st.latestAdvice && !st.latestAdvice->unlockShop, "advice never unlockShop");
    check(st.latestAdviceSummary.find("不自动") != std::string::npos, "summary marks non-auto");
    check(st.latestAdviceSummary.find("Advise") != std::string::npos, "summary contains Advise");
    check(st.latestAdviceSummary.find("池剩余区间") != std::string::npos, "summary includes pool remaining interval");
    check(st.latestAdviceSummary.find("0xBBBB0002") != std::string::npos, "summary includes offerToken hex");
    check(st.localSeq == 11 && st.consecutiveFailures == 0, "status localSeq/consecutiveFailures updated");
    check(st.sceneEpoch == 100 && st.processEpoch == 3, "status epochs updated from valid snapshot");
    check(!isArmedState(st.state), "status never Armed");

    auto keepPtr = ctrl.latestSnapshot();
    const uint64_t keptSeq = keepPtr->localSeq;
    const int keptGold = keepPtr->gold;
    jcc::game::GameSnapshot nextSnap = makeValidSnap(99, 101, 3);
    nextSnap.gold = 7;
    nextSnap.goldMirror = 7;
    src.fallback = nextSnap;
    ctrl.tick();
    check(keepPtr->localSeq == keptSeq && keepPtr->gold == keptGold,
          "previously published immutable snapshot unchanged after next tick");
    check(ctrl.latestSnapshot() != nullptr && ctrl.latestSnapshot()->localSeq == 99, "new snapshot published");
    check(ctrl.latestSnapshot().get() != keepPtr.get(), "new shared_ptr instance published (not mutated in place)");

    ctrl.setWishlist({101}, 0, 3);
    src.fallback = makeValidSnap(100, 101, 3);
    ctrl.tick();
    check(ctrl.status().latestAdvice && ctrl.status().latestAdvice->buy &&
          ctrl.status().latestAdvice->slotIndex == 0 && ctrl.status().latestAdvice->expectedCost == 1,
          "wishlist 101 selects slot 0 cost 1");

    // Picker D01 fallback: first wish blocked by goldFloor falls through to next wishlist item.
    ctrl.setWishlist({201, 101}, 49, 3); // 201: 50-2=48 < 49 fails, then 101: 50-1=49 >= 49 passes
    ctrl.tick();
    check(ctrl.status().latestAdvice && ctrl.status().latestAdvice->buy &&
          ctrl.status().latestAdvice->slotIndex == 0 && ctrl.status().latestAdvice->expectedCost == 1,
          "goldFloor D01 fallback buys cheaper next wishlist slot 0");

    ctrl.setWishlist({201}, 49, 3); // only wish 201 blocked by floor -> Hold
    ctrl.tick();
    check(ctrl.status().latestAdvice && !ctrl.status().latestAdvice->buy, "goldFloor blocks buy");
    check(ctrl.status().latestAdvice && ctrl.status().latestAdvice->detailCode == "BelowGoldFloor",
          "goldFloor detailCode BelowGoldFloor");
    check(ctrl.status().latestAdviceSummary.find("暂不买") != std::string::npos, "Hold summary text");

    ctrl.setWishlist({}, 0, 3);
    ctrl.tick();
    check(ctrl.status().latestAdvice && !ctrl.status().latestAdvice->buy &&
          ctrl.status().latestAdvice->detailCode == "WishlistEmpty", "empty wishlist Hold WishlistEmpty");
}

void testFailureBackoffPauseAndResume() {
    using jcc::app::AppState;
    FakeSource src;
    jcc::test::MockReadBackend be;
    be.open();
    auto cfg = baseConfig();
    cfg.maxConsecutiveFailures = 4;
    jcc::app::RuntimeController ctrl(src, be, cfg);
    std::vector<AppState> bindStates;
    src.bindHook = [&]() { bindStates.push_back(ctrl.state()); };
    ctrl.setPoolModel(makeTestPool());
    ctrl.setWishlist({201}, 0, 3);
    check(ctrl.start(), "backoff test start ok");

    src.fallback = makeValidSnap(1, 5, 3);
    src.fallbackSet = true;
    ctrl.tick();
    check(ctrl.status().consecutiveFailures == 0, "good tick resets failures to 0");
    check(ctrl.status().latestAdvice.has_value(), "good tick produced advice before failures");

    jcc::game::GameSnapshot bad = makeValidSnap(2, 5, 3);
    bad.validForRead = false;
    bad.stale = true;
    bad.staleReason = "injected read failure";
    src.fallback = bad;

    uint64_t prevDelay = 0;
    const uint64_t expectedDelays[4] = {400, 800, 1600, 3200};
    for (int i = 1; i <= 4; ++i) {
        auto p = ctrl.tick();
        const auto st = ctrl.status();
        char label[160];
        std::snprintf(label, sizeof(label), "failure %d consecutiveFailures incremented", i);
        check(st.consecutiveFailures == i, label);
        std::snprintf(label, sizeof(label), "failure %d nextDelay monotonic and <=5000", i);
        check(st.nextDelayMs >= prevDelay && st.nextDelayMs <= 5000, label);
        std::snprintf(label, sizeof(label), "failure %d exact backoff value", i);
        check(st.nextDelayMs == expectedDelays[i - 1], label);
        prevDelay = st.nextDelayMs;
        std::snprintf(label, sizeof(label), "failure %d retains previous published snapshot", i);
        check(p != nullptr && p->localSeq == 1, label);
        if (i < 4) {
            std::snprintf(label, sizeof(label), "failure %d not yet paused", i);
            check(ctrl.state() != AppState::Paused, label);
        }
    }

    check(ctrl.state() == AppState::Paused, "4th consecutive failure enters Paused");
    check(!ctrl.status().latestAdvice.has_value(), "pause clears latestAdvice");
    check(ctrl.status().lastTransitionReason == "consecutive read failures exceeded limit",
          "failure pause reason string");
    check(!ctrl.status().lastError.empty(), "failure pause lastError populated");

    const int pollBeforePaused = src.pollCalls;
    for (int i = 0; i < 3; ++i) {
        auto p = ctrl.tick();
        check(p != nullptr && p->localSeq == 1, "Paused tick returns retained lastPublished");
        check(ctrl.state() == AppState::Paused, "Paused tick stays Paused");
    }
    check(src.pollCalls == pollBeforePaused, "Paused ticks never call source.poll()");

    // Resume with failing bind stays Paused.
    src.bindShouldSucceed = false;
    const int bindsBefore = src.bindCalls;
    ctrl.resumeFromPause();
    check(ctrl.state() == AppState::Paused, "resume with failing bind stays Paused");
    check(src.bindCalls == bindsBefore + 1, "resume attempted bindProcess");
    check(!bindStates.empty() && bindStates.back() == AppState::Validating,
          "resume bindProcess ran while state==Validating");

    // Resume with good bind lands in ReadOnly (never straight to Advising/Armed).
    src.bindShouldSucceed = true;
    ctrl.resumeFromPause();
    check(ctrl.state() == AppState::ReadOnly, "resume success lands in ReadOnly first");
    check(!isArmedState(ctrl.state()) && ctrl.state() != AppState::Advising,
          "resume never goes straight to Advising/Armed");
    check(!bindStates.empty() && bindStates.back() == AppState::Validating,
          "resume success also observed Validating inside bind");

    src.fallback = makeValidSnap(20, 5, 3);
    auto pub = ctrl.tick();
    check(pub != nullptr && pub->localSeq == 20, "post-resume tick publishes fresh snapshot");
    check(ctrl.state() == AppState::Advising, "post-resume valid tick enters Advising");
    check(ctrl.status().consecutiveFailures == 0, "post-resume failures reset");

    // Stopping state behavior via blocking unbind hook outside mtx.
    std::atomic<bool> unbindEntered{false};
    std::atomic<bool> releaseUnbind{false};
    src.unbindHook = [&]() {
        unbindEntered.store(true, std::memory_order_release);
        for (int i = 0; i < 2000 && !releaseUnbind.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    std::thread stopper([&]() { ctrl.stop(); });
    bool sawEntered = false;
    for (int i = 0; i < 1000 && !sawEntered; ++i) {
        sawEntered = unbindEntered.load(std::memory_order_acquire);
        if (!sawEntered) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(sawEntered, "stop reached unbind hook");
    check(ctrl.state() == AppState::Stopping, "state()==Stopping observable while unbind blocks outside lock");
    check(!ctrl.start(), "start() during Stopping returns false");
    const int pollsAtStopping = src.pollCalls;
    ctrl.tick();
    check(src.pollCalls == pollsAtStopping, "tick() during Stopping does not poll source");
    releaseUnbind.store(true, std::memory_order_release);
    stopper.join();
    src.unbindHook = nullptr;
    check(ctrl.state() == AppState::Detached, "stop completes to Detached");
    check(ctrl.latestSnapshot() == nullptr, "stop clears lastPublished");
    check(src.unbindCalls == 1, "stop called source.unbind once");
    check(!ctrl.panicActive(), "stop clears panic flag");
    check(ctrl.start(), "start after stop can re-attach cleanly");
    check(ctrl.state() == AppState::Advising, "restart after stop reaches Advising");
}

void testRequireValidForAutoGate() {
    using jcc::app::AppState;
    {
        FakeSource src;
        jcc::test::MockReadBackend be;
        be.open();
        auto cfg = baseConfig();
        cfg.requireValidForAutoForAdvice = true;
        jcc::app::RuntimeController ctrl(src, be, cfg);
        ctrl.setPoolModel(makeTestPool());
        ctrl.setWishlist({201}, 0, 3);
        ctrl.start();

        jcc::game::GameSnapshot s = makeValidSnap(1, 1, 3);
        s.validForAuto = false;
        src.fallback = s;
        src.fallbackSet = true;
        ctrl.tick();
        check(!ctrl.status().latestAdvice.has_value(), "requireValidForAuto blocks advice when validForAuto=false");
        check(ctrl.status().latestAdviceSummary.find("validForAuto") != std::string::npos,
              "validForAuto gate summary explains degradation");
        check(ctrl.state() == AppState::Advising, "advise mode still Advising (text-only)");
        check(!ctrl.isActionAllowed(), "isActionAllowed false under advise gate");

        s.validForAuto = true;
        s.localSeq = 2;
        src.fallback = s;
        ctrl.tick();
        check(ctrl.status().latestAdvice && ctrl.status().latestAdvice->buy,
              "validForAuto=true allows advice when gate enabled");
    }
    {
        FakeSource src;
        jcc::test::MockReadBackend be;
        be.open();
        auto cfg = baseConfig();
        cfg.requireValidForAutoForAdvice = false;
        jcc::app::RuntimeController ctrl(src, be, cfg);
        ctrl.setPoolModel(makeTestPool());
        ctrl.setWishlist({201}, 0, 3);
        ctrl.start();
        jcc::game::GameSnapshot s = makeValidSnap(1, 1, 3);
        s.validForAuto = false;
        src.fallback = s;
        src.fallbackSet = true;
        ctrl.tick();
        check(ctrl.status().latestAdvice && ctrl.status().latestAdvice->buy,
              "requireValidForAuto=false allows advise on validForRead snapshot");
    }
}

void testPanicAndEventAndThreading() {
    using jcc::app::AppState;
    FakeSource src;
    jcc::test::MockReadBackend be;
    be.open();
    jcc::app::RuntimeController ctrl(src, be, baseConfig());
    ctrl.setPoolModel(makeTestPool());
    ctrl.setWishlist({201}, 0, 3);
    src.fallback = makeValidSnap(1, 3, 3);
    src.fallbackSet = true;
    ctrl.start();
    ctrl.tick();
    check(ctrl.status().latestAdvice.has_value(), "advice present before panic");

    HANDLE h = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    check(h != nullptr, "CreateEventW manual-reset handle created");
    if (!h) return;
    ::ResetEvent(h);

    ctrl.panic("hotkey", h);
    check(ctrl.panicActive(), "panicActive immediately true without tick()");
    check(!ctrl.isActionAllowed(), "isActionAllowed immediately false on panic");
    check(::WaitForSingleObject(h, 0) == WAIT_OBJECT_0, "panic SetEvent signaled Win32 event handle");
    check(!ctrl.status().latestAdvice.has_value(), "panic clears stale advice immediately");
    check(ctrl.status().lastTransitionReason == "hotkey", "panic records reason string");

    const int pollBefore = src.pollCalls;
    ctrl.tick();
    check(ctrl.state() == AppState::Paused, "tick after panic enters Paused");
    check(src.pollCalls == pollBefore, "panic tick does not call source.poll()");
    check(ctrl.panicActive() && ctrl.status().panicActive, "panic flag stays active across Paused ticks");
    ctrl.tick();
    check(src.pollCalls == pollBefore, "second panic Paused tick also avoids source.poll()");

    // Concurrent panic from multiple threads + tick observer: must not race/crash/deadlock.
    HANDLE h2 = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    check(h2 != nullptr, "second event handle created");
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < 40; ++i) {
                if (t % 2 == 0) {
                    ctrl.panic("thread panic", t == 0 ? h2 : nullptr);
                } else {
                    ctrl.tick();
                    (void)ctrl.status();
                    (void)ctrl.panicActive();
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    check(ctrl.panicActive(), "panicActive still true after concurrent panic/tick threads");
    if (h2) {
        check(::WaitForSingleObject(h2, 0) == WAIT_OBJECT_0, "threaded panic signaled event handle");
        ::CloseHandle(h2);
    }
    ctrl.tick();
    check(ctrl.state() == AppState::Paused, "after threaded panic tick state Paused");
    check(!ctrl.isActionAllowed(), "isActionAllowed false after threaded panic");

    ctrl.resumeFromPause();
    check(!ctrl.panicActive(), "resume clears panicActive");
    check(ctrl.state() == AppState::ReadOnly, "resume after panic lands in ReadOnly");

    ctrl.panic(nullptr, nullptr); // null reason / null handle safety
    check(ctrl.panicActive(), "panic(nullptr, nullptr) safe and sets flag");
    ctrl.stop();
    check(ctrl.state() == AppState::Detached, "stop from panic clears to Detached");
    check(!ctrl.panicActive(), "stop resets panic flag");
    check(ctrl.latestSnapshot() == nullptr, "stop after panic clears snapshot");

    ::CloseHandle(h);
}

void testLeaseAndDriverHealth() {
    using jcc::app::AppState;
    FakeSource src;
    jcc::test::MockReadBackend be;
    be.open();
    auto cfg = baseConfig();
    jcc::app::RuntimeController ctrl(src, be, cfg);
    ctrl.setPoolModel(makeTestPool());
    ctrl.setWishlist({201}, 0, 3);
    src.fallback = makeValidSnap(1, 10, 3);
    src.fallbackSet = true;
    check(ctrl.start(), "lease test start ok");

    be.lease_.connected = false;
    int pollsBefore = src.pollCalls;
    ctrl.tick();
    check(ctrl.state() == AppState::Paused, "lease disconnected -> Paused");
    check(src.pollCalls == pollsBefore, "lease disconnect pauses before source.poll()");
    check(ctrl.status().lastTransitionReason == "driver disconnected or memory not ready",
          "lease disconnect reason string");
    check(!ctrl.status().latestAdvice.has_value(), "lease pause clears advice");

    be.lease_.connected = true;
    be.lease_.remainingSeconds = cfg.leaseWarnSeconds - 10; // 1790 > leaseStopSeconds(60)
    ctrl.resumeFromPause();
    check(ctrl.state() == AppState::ReadOnly, "lease recovered resume -> ReadOnly");
    ctrl.tick();
    check(ctrl.state() == AppState::Advising, "lease warning zone still advises (only warns)");
    check(ctrl.status().leaseWarning, "leaseWarning true within warn threshold");
    check(ctrl.status().leaseRemainingSeconds == cfg.leaseWarnSeconds - 10, "leaseRemainingSeconds reported");

    be.lease_.remainingSeconds = 30; // <= leaseStopSeconds(60)
    ctrl.tick();
    check(ctrl.state() == AppState::Paused, "lease near expiry enters Paused");
    check(ctrl.status().lastTransitionReason == "lease near expiry", "lease near expiry reason");
    check(ctrl.status().leaseWarning, "lease near expiry also sets leaseWarning");

    be.lease_.remainingSeconds = 80000;
    be.lease_.memReady = false;
    ctrl.resumeFromPause();
    ctrl.tick();
    check(ctrl.state() == AppState::Paused, "memReady=false enters Paused");
    be.lease_.memReady = true;

    be.lease_.driverInitialized = false;
    ctrl.resumeFromPause();
    ctrl.tick();
    check(ctrl.state() == AppState::Paused, "driverInitialized=false enters Paused");
    check(ctrl.status().lastTransitionReason == "driver not initialized", "driver not initialized reason");
    be.lease_.driverInitialized = true;

    be.lease_.queried = false;
    ctrl.resumeFromPause();
    pollsBefore = src.pollCalls;
    ctrl.tick();
    check(ctrl.state() == AppState::Paused, "leaseStatus queried=false enters Paused");
    check(ctrl.status().lastTransitionReason == "driver lease status unavailable", "lease unavailable reason");
    check(src.pollCalls == pollsBefore, "lease unavailable pauses before source.poll()");
    be.lease_.queried = true;

    ctrl.resumeFromPause();
    ctrl.tick();
    check(ctrl.state() == AppState::Advising && !ctrl.status().leaseWarning, "healthy lease resumes Advising without warning");
}

void testSceneEpochAndMakePickContext() {
    using jcc::app::AppState;
    {
        FakeSource src;
        jcc::test::MockReadBackend be;
        be.open();
        jcc::app::RuntimeController ctrl(src, be, baseConfig());
        ctrl.start();
        src.queue.push_back(makeValidSnap(1, 41, 3));
        src.queue.push_back(makeValidSnap(2, 42, 3));
        src.queue.push_back(makeValidSnap(3, 42, 6));
        src.queue.push_back(makeValidSnap(4, 42, 6));
        ctrl.tick();
        check(ctrl.status().sceneEpoch == 41, "sceneEpoch tracked frame 1");
        ctrl.tick();
        check(ctrl.status().sceneEpoch == 42 && ctrl.latestSnapshot()->sceneEpoch == 42,
              "sceneEpoch updated to new scene on frame 2");
        ctrl.tick();
        check(ctrl.state() == AppState::Advising, "turnState transition tick healthy");
        ctrl.tick();
        check(ctrl.status().sceneEpoch == 42 && ctrl.status().localSeq == 4, "same scene subsequent ticks healthy");
    }

    jcc::game::GameSnapshot s = makeValidSnap(42, 77, 7);
    s.gold = 33;
    s.benchCapacity = 9;
    s.shopLockKnown = true;
    s.shopLocked = true;
    s.shop.clear();

    auto sa = makeShopSlot(0, 0, 101, 101, 1, 1, 20, 111);
    sa.sold = true;
    s.shop.push_back(sa); // Sold (sold takes precedence over occupied)

    auto sb = makeShopSlot(1, 1, 201, 201, 2, -1, 20, 222);
    s.shop.push_back(sb); // Available with unknown cost (-1 -> nullopt), star 2

    jcc::game::ShopSlot sc;
    sc.index = 2; sc.iPos = 2; sc.occupied = false; sc.sold = false;
    sc.definitionId = 0; sc.poolKey = 0; sc.star = 0; sc.cost = 1; sc.offerToken = 333;
    s.shop.push_back(sc); // Empty, default star 1

    auto sd = makeShopSlot(4, -1, 101, 101, 1, 1, 20, 444);
    sd.occupied = false; sd.sold = true; // fallback to index when iPos<0; Sold
    s.shop.push_back(sd);

    auto se = makeShopSlot(5, 4, INT64_MAX, 101, 1, 1, 20, 555); // definitionId overflow -> 0 -> Empty
    s.shop.push_back(se);
    s.shopListSize = static_cast<int>(s.shop.size());
    s.units.clear();

    auto addUnit = [&](int64_t poolKey, int star, uint64_t uid, int64_t chair, bool bench,
                       bool mirror, bool locked) {
        jcc::game::UnitInstance u;
        u.definitionId = poolKey;
        u.poolKey = poolKey;
        u.star = star;
        u.instanceUid = uid;
        u.ownerChairId = chair;
        u.onBench = bench;
        u.isMirror = mirror;
        u.lockedForMerge = locked;
        u.poolEligible = true;
        s.units.push_back(u);
    };
    addUnit(101, 2, 1001, 2, false, false, true);  // local board
    addUnit(201, 1, 1002, 2, true, false, false);  // local bench 1
    addUnit(301, 1, 1003, 2, true, false, false);  // local bench 2
    addUnit(101, 1, 1004, 2, true, true, false);   // local mirror on bench -> excluded
    addUnit(101, 3, 2001, 5, false, false, false); // opponent board -> excluded
    addUnit(201, 1, 2002, 5, true, false, false);  // opponent bench -> excluded
    addUnit(101, 1, 3001, -1, true, false, false); // unattributed -> excluded

    const auto ctx = jcc::app::RuntimeController::makePickContext(s, 123456);
    check(ctx.shopSlots.size() == 5, "makePickContext shop slot count");
    check(ctx.shopSlots[0].availability == jcc::pick::SlotAvailability::Sold, "slot sold -> Sold");
    check(ctx.shopSlots[0].slotIndex == 0 && ctx.shopSlots[0].offerToken == 111, "slot 0 index/token");
    check(ctx.shopSlots[1].availability == jcc::pick::SlotAvailability::Available, "occupied unsold slot -> Available");
    check(!ctx.shopSlots[1].shopCost.has_value(), "cost=-1 -> shopCost nullopt");
    check(ctx.shopSlots[1].star == 2, "slot star 2 preserved");
    check(ctx.shopSlots[2].availability == jcc::pick::SlotAvailability::Empty, "unoccupied -> Empty");
    check(ctx.shopSlots[2].star == 1, "star<=0 defaults to 1");
    check(ctx.shopSlots[3].slotIndex == 4 && ctx.shopSlots[3].availability == jcc::pick::SlotAvailability::Sold,
          "iPos<0 falls back to index and sold maps to Sold");
    check(ctx.shopSlots[4].definitionId == 0, "definitionId overflow narrows to 0");

    check(ctx.shopLocked, "shopLocked mapped when shopLockKnown");
    check(ctx.gold == 33, "gold mapped");
    check(ctx.benchCapacity == 9, "benchCapacity mapped");
    check(ctx.benchFree == 7, "benchFree = 9 - 2 non-mirror local bench units");
    check(ctx.boardUnits.size() == 1, "boardUnits only 1 local non-mirror board unit");
    check(ctx.benchUnits.size() == 2, "benchUnits only 2 local non-mirror bench units");
    check(ctx.boardUnits.size() == 1 && ctx.boardUnits[0].poolKey == 101 &&
          ctx.boardUnits[0].star == 2 && ctx.boardUnits[0].instanceUid == 1001 &&
          ctx.boardUnits[0].lockedForMerge,
          "boardUnits OwnedUnit fields mapped exactly");
    check(ctx.benchUnits.size() == 2 && ctx.benchUnits[0].instanceUid == 1002 &&
          ctx.benchUnits[1].instanceUid == 1003 && ctx.benchUnits[0].poolKey == 201 &&
          ctx.benchUnits[1].poolKey == 301,
          "benchUnits uids and poolKeys mapped in order");

    check(ctx.stageKey == 7 && ctx.snapshotSeq == 42 && ctx.capturedAtMs == static_cast<int64_t>(s.capturedAtMs),
          "stageKey/snapshotSeq/capturedAtMs mapped");
    check(ctx.nowMonoMs == 123456 && ctx.actionsThisStage == 0 && ctx.randomSeed == 0,
          "nowMonoMs/actionsThisStage/randomSeed initialized");

    jcc::game::GameSnapshot s2 = makeValidSnap(1, 1, 3);
    s2.gold = -1;
    s2.benchCapacity = 0;
    s2.shopLockKnown = false;
    s2.shopLocked = true;
    const auto ctx2 = jcc::app::RuntimeController::makePickContext(s2, 999);
    check(ctx2.gold == 0, "negative gold clamped to 0");
    check(ctx2.benchCapacity == 9 && ctx2.benchFree == 9, "unknown benchCapacity defaults to 9 free");
    check(!ctx2.shopLocked, "shopLockKnown=false maps shopLocked=false");
}

void testReplayAdvicePureAndDeterministic() {
    std::vector<jcc::game::GameSnapshot> seq;
    seq.push_back(makeValidSnap(1, 10, 3));
    jcc::game::GameSnapshot bad = makeValidSnap(2, 10, 3);
    bad.validForRead = false;
    bad.stale = true;
    seq.push_back(bad);
    seq.push_back(makeValidSnap(3, 10, 3));
    seq.push_back(makeValidSnap(4, 11, 3));
    seq.push_back(makeValidSnap(5, 11, 6));

    FakeSource src;
    jcc::test::MockReadBackend be;
    be.open();
    jcc::app::RuntimeController ctrl(src, be, baseConfig());
    ctrl.setPoolModel(makeTestPool());
    ctrl.setWishlist({201, 101}, 0, 3);
    src.fallback = makeValidSnap(99, 50, 3);
    src.fallbackSet = true;
    ctrl.start();
    ctrl.tick();
    const auto statusBefore = ctrl.status();
    const int pollsBefore = src.pollCalls;

    const auto r1 = ctrl.replayAdvice(seq);
    const auto r2 = ctrl.replayAdvice(seq);

    check(r1.size() == seq.size() && r2.size() == seq.size(), "replayAdvice output size equals input");
    check(!r1[1].has_value() && !r2[1].has_value(), "replayAdvice invalid/stale frame yields nullopt");
    for (size_t i = 0; i < seq.size(); ++i) {
        if (i == 1) continue;
        check(r1[i].has_value() && r2[i].has_value(), "replayAdvice valid frame yields decision");
        if (!r1[i].has_value() || !r2[i].has_value()) continue;
        const auto& a = *r1[i];
        const auto& b = *r2[i];
        check(a.buy == b.buy, "replay deterministic buy");
        check(a.slotIndex == b.slotIndex, "replay deterministic slotIndex");
        check(a.offerToken == b.offerToken, "replay deterministic offerToken");
        check(a.expectedCost == b.expectedCost, "replay deterministic expectedCost");
        check(a.notBeforeMonoMs == b.notBeforeMonoMs, "replay deterministic notBeforeMonoMs");
        check(a.detailCode == b.detailCode, "replay deterministic detailCode");
        check(a.buy && a.slotIndex == 1, "replay expected buy slot 1 on sample wishlist");
    }

    const auto statusAfter = ctrl.status();
    check(ctrl.status().ticks == statusBefore.ticks, "replayAdvice pure: ticks unchanged");
    check(src.pollCalls == pollsBefore, "replayAdvice pure: no source.poll()");
    check(ctrl.latestSnapshot() && ctrl.latestSnapshot()->localSeq == 99, "replayAdvice pure: lastPublished untouched");
    check(statusAfter.latestAdviceSummary == statusBefore.latestAdviceSummary, "replayAdvice pure: status advice summary untouched");
    check(be.ioStats().readCalls == 0, "replayAdvice pure: zero backend memory reads");

    // Empty sequence edge case
    const std::vector<jcc::game::GameSnapshot> emptySeq;
    check(ctrl.replayAdvice(emptySeq).empty(), "replayAdvice empty input returns empty vector");
}

} // namespace

int main() {
    testStateNamesAndInitial();
    testStartAndBindValidating();
    testTickAdviceAndImmutability();
    testFailureBackoffPauseAndResume();
    testRequireValidForAutoGate();
    testPanicAndEventAndThreading();
    testLeaseAndDriverHealth();
    testSceneEpochAndMakePickContext();
    testReplayAdvicePureAndDeterministic();

    std::printf("[app_test] passed=%d failed=%d total=%d\n", g_pass, g_fail, g_pass + g_fail);
    if (g_fail == 0) {
        std::printf("[ OK ] app_test all checks passed (Observe/Advise read-only controller, offline)\n");
        return 0;
    }
    return 1;
}
