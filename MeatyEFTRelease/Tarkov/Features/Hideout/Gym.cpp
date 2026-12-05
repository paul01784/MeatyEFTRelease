#include "Gym.h"
#include "HideoutOverview.h"

#include "../../SDK/EftOffsets.h"
#include "../../Unity/UnityOffsets.h"
#include "../../Unity/UnityContainers.h"
#include "../../Unity/Transform.h"
#include "../../../Core/Utilities.h"
#include "../../../memory/Memory.h"
#include "../../../memory/ScatterReadBatch.h"
#include "../../../Core/InputDevice.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

Gym GYM;

namespace
{
    constexpr DmaCacheMode kGymReadMode = DmaCacheMode::Uncached;
    constexpr bool kWriteDebugFiles = false;
    constexpr auto kHideoutScanInterval = std::chrono::seconds(1);
    constexpr std::uint64_t kEftComponentObjectClassOffset = 0x38;
    constexpr std::uint64_t kObjectClassManagedBehaviourOffset = 0x10;
    constexpr auto kTransformResolveInterval = std::chrono::milliseconds(100);
    constexpr std::int32_t kMaxTransformIndex = 1'000'000;
    constexpr std::int32_t kGymAreaType = 23;
    constexpr std::uint64_t kUnityImageFillAmountOffset = 0xFC;

#pragma pack(push, 8)

    struct GymComponentArray
    {
        std::uint64_t entries{};
        std::uint64_t memoryLabel{};
        std::uint64_t size{};
        std::uint64_t capacity{};
    };

    struct GymComponentEntry
    {
        std::uint64_t unknown0{};
        std::uint64_t unknown1{};
        std::uint64_t component{};
    };

    struct GymHideoutDictionaryEntry
    {
        std::int32_t hashCode{};
        std::int32_t next{};
        std::int32_t key{};
        std::int32_t padding{};
        std::uint64_t value{};
    };

    static_assert(offsetof(GymComponentArray, size) == UnityOffsets::ComponentArray_SizeOffset);
    static_assert(offsetof(GymComponentArray, capacity) == UnityOffsets::ComponentArray_CapacityOffset);
    static_assert(offsetof(GymComponentEntry, component) == 0x10);
    static_assert(sizeof(GymComponentEntry) == UnityOffsets::GameObject_ComponentStepOffset);

}

Gym::~Gym()
{
    Stop();
}

void Gym::Configure(bool enabled, bool autoClick, bool inRaid, bool dmaReady)
{
    inRaid_.store(inRaid, std::memory_order_release);
    dmaReady_.store(dmaReady, std::memory_order_release);
    autoClickEnabled_.store(autoClick, std::memory_order_release);
    enabled_.store(enabled, std::memory_order_release);

    const bool active = enabled && !inRaid && dmaReady;
    const bool wasActive = runtimeActive_.exchange(active, std::memory_order_acq_rel);
    if (active != wasActive)
    {
        generation_.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> snapshotLock(snapshotMutex_);
        snapshot_ = {};
    }

    if (active)
    {
        std::lock_guard<std::mutex> workerLock(workerMutex_);
        if (!worker_.joinable())
            worker_ = std::jthread([this](std::stop_token stopToken) { WorkerLoop(stopToken); });
    }
}

void Gym::SetOverviewScanActive(const bool active)
{
    overviewScanActive_.store(active, std::memory_order_release);
}

void Gym::Stop()
{
    std::jthread worker;
    {
        std::lock_guard<std::mutex> workerLock(workerMutex_);
        if (!worker_.joinable())
            return;
        worker = std::move(worker_);
    }

    worker.request_stop();
}

void Gym::WorkerLoop(std::stop_token stopToken)
{
    std::uint64_t workerGeneration = (std::numeric_limits<std::uint64_t>::max)();

    while (!stopToken.stop_requested())
    {
        const std::uint64_t generation = generation_.load(std::memory_order_acquire);
        if (!ShouldRead(generation))
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        if (workerGeneration != generation)
        {
            ResetWorkerState();
            workerGeneration = generation;
        }

        const bool liveQte = Update();
        // A spawned object that is still resolving also needs the fast cadence.
        const int sleepMilliseconds = liveQte ? 1 : 5;

        for (int elapsed = 0; elapsed < sleepMilliseconds && !stopToken.stop_requested(); ++elapsed)
        {
            if (!ShouldRead(generation))
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

bool Gym::Update()
{
    const auto updateStarted = std::chrono::steady_clock::now();
    const std::uint64_t generation = generation_.load(std::memory_order_acquire);
    GymSnapshot state{};
    state.updateSerial = ++updateSerial_;

    const auto finish = [&](bool active)
    {
        state.updateMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - updateStarted).count();
        state.autoClickEnabled = autoClickEnabled_.load(std::memory_order_acquire);
        state.inputDeviceConnected = inputDevice.IsConnected();
        state.autoClickCount = autoClickCount_;
        state.lastAutoClickSucceeded = lastAutoClickSucceeded_;
        state.lastAutoClickEvent = lastAutoClickEvent_;
        state.lastClickSampleAgeMilliseconds = lastClickSampleAgeMilliseconds_;
        state.lastClickDurationMilliseconds = lastClickDurationMilliseconds_;
        if (ShouldRead(generation))
            RecordCircleTiming(state);

        // These are presentation-only readiness flags. The original resolver
        // logic above continues to use the real controller/static-field state.
        state.staticFieldsResolved = state.staticFieldsValid;
        state.controllerSpawned = state.controllerValid;
        state.resolverReady = state.hideoutAreaValid && state.controllerValid;
        state.readyToStart = state.resolverReady && state.inputDeviceConnected && state.spawnedListValid && state.spawnedCount == 0;

        // _spawnedQtes is transient in EFT. Keep the last observed address in
        // the published snapshot so Debug does not look as if our code clears
        // it every frame. This does NOT feed back into resolver logic because
        // every Update() starts from a fresh local GymSnapshot.
        if (Utils::valid_pointer(state.spawnedQtes))
            lastPublishedSpawnedQtes_ = state.spawnedQtes;
        else if (Utils::valid_pointer(lastPublishedSpawnedQtes_))
            state.spawnedQtes = lastPublishedSpawnedQtes_;

        if (!state.autoClickEnabled)
        {
            state.autoClickStatus = "Disabled";
        }
        else if (state.autoClickStatus.empty())
        {
            if (!state.inputDeviceConnected)
                state.autoClickStatus = "Waiting for input-device connection";
            else if (state.readyToStart)
                state.autoClickStatus = "Ready - start the gym game";
            else if (!state.resolverReady && !state.shrinkingCircleValid)
                state.autoClickStatus = "Preparing Gym AutoPress";
            else if (!state.shrinkingCircleValid || !state.workoutActive)
                state.autoClickStatus = "Waiting for live QTE";
            else if (!state.circleScaleValid)
                state.autoClickStatus = "Waiting for valid circle scale";
            else
                state.autoClickStatus = "Waiting for success window";
        }

        if (!state.shrinkingCircleValid)
        {
            lastObservedCircle_ = 0;
            lastScaleSampleAt_ = {};
            scaleMotionCircle_ = 0;
            scaleMotionReference_ = 0.0f;
            lastCircleMotionAt_ = {};
            lastPredictedSuccess_ = false;
        }

        PublishSnapshot(std::move(state), generation);
        return active;
    };

    if (!ShouldRead(generation))
        return finish(false);

    auto phaseStarted = std::chrono::steady_clock::now();
    bool reusePreparation = preparedState_.controllerValid && preparedAt_ != std::chrono::steady_clock::time_point{} &&
        (updateStarted - preparedAt_ < std::chrono::seconds(1) || lastObservedCircle_ != 0) &&
        HIDEOUT_OVERVIEW.GetSnapshot().hideoutController == preparedState_.hideoutController;
    if (reusePreparation)
    {
        std::uint64_t controllerClass = 0;
        std::uint64_t workoutController = 0;
        ScatterReadBatch validate(mem, kGymReadMode, "Gym prepared controller validation");
        const bool queued = validate.Add(preparedState_.qteController, controllerClass) &&
            validate.Add(preparedState_.workoutBehaviour + sdk::WorkoutBehaviour::QteController, workoutController);
        reusePreparation = queued && validate.Execute() && controllerClass == preparedState_.qteControllerClass &&
            workoutController == preparedState_.qteController;
    }
    if (reusePreparation)
    {
        state = preparedState_;
        state.updateSerial = updateSerial_;
    }
    else
    {
        // Hideout discovery is diagnostic context, not a prerequisite for the
        // supplied TypeInfo/QTE chain. This keeps the useful resolver stages live
        // if a game update renames the Hideout behaviour.
        (void)ResolveHideoutArea(state, generation);

        if (!ShouldRead(generation))
            return finish(false);

        const std::uint64_t typeInfoTable = ResolveTypeInfoTable();
        state.typeInfoTable = typeInfoTable;
        state.typeInfoValid = Utils::valid_pointer(typeInfoTable);

        if (!state.typeInfoValid)
            return finish(false);

        const std::uint64_t overlayClass = ResolveClass(typeInfoTable, sdk::HideoutAreaQTEOverlay::TypeIndex, "HideoutAreaQTEOverlay");
        const std::uint64_t qteControllerClass = ResolveClass(typeInfoTable, sdk::QTEController::TypeIndex, "QTEController");
        const std::uint64_t shrinkingCircleClass = ResolveClass(typeInfoTable, sdk::ShrinkingCircleQTE::TypeIndex, "ShrinkingCircleQTE");

        if (!ShouldRead(generation))
            return finish(false);

        state.overlayClass = overlayClass;
        state.overlayClassValid = Utils::valid_pointer(overlayClass);
        state.qteControllerClass = qteControllerClass;
        state.qteControllerClassValid = Utils::valid_pointer(qteControllerClass);
        state.shrinkingCircleClass = shrinkingCircleClass;
        state.shrinkingCircleClassValid = Utils::valid_pointer(shrinkingCircleClass);
        state.directObjectScanAttempted = lastDirectQteScan_ != std::chrono::steady_clock::time_point{};
        state.directObjectScanCount = lastDirectQteObjectCount_;

        state.qteController = ResolveQteControllerFromHideoutScan(state);
        state.controllerValid = Utils::valid_pointer(state.qteController);
        if (state.controllerValid)
        {
            state.controllerResolver = "Saved Hideout scan -> HideoutController -> Gym -> WorkoutBehaviour";
            // Templates are prefab definitions. Never use their action as a live instance.
            state.templateCircle = ResolveCircleFromQteTemplates(state.qteController, shrinkingCircleClass, state);
            LearnComponentLinks(state.templateCircle, state);
            const auto qteDataNow = std::chrono::steady_clock::now();
            if (qteDataDiagnosticsController_ != state.qteController || qteDataDiagnosticsAt_ == std::chrono::steady_clock::time_point{} ||
                qteDataNow - qteDataDiagnosticsAt_ >= std::chrono::milliseconds(500))
            {
                ReadQteDataDiagnostics(state.qteController, state);
                qteDataDiagnosticsAt_ = qteDataNow;
                qteDataDiagnosticsController_ = state.qteController;
                qteDataDiagnosticsCount_ = state.qteDataCount;
                gymQteDataDiagnosticsCount_ = state.gymQteDataCount;
                quickTimeEventDiagnosticsCount_ = state.quickTimeEventCount;
                qteDataDiagnosticsStatus_ = state.qteDataStatus;
            }
            else
            {
                state.qteDataCount = qteDataDiagnosticsCount_;
                state.gymQteDataCount = gymQteDataDiagnosticsCount_;
                state.quickTimeEventCount = quickTimeEventDiagnosticsCount_;
                state.qteDataStatus = qteDataDiagnosticsStatus_;
            }
        }

        preparedState_ = state;
        preparedAt_ = updateStarted;
    }

    state.preparationMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phaseStarted).count();
    phaseStarted = std::chrono::steady_clock::now();
    const std::uint64_t overlayClass = state.overlayClass;
    const std::uint64_t qteControllerClass = state.qteControllerClass;
    const std::uint64_t shrinkingCircleClass = state.shrinkingCircleClass;
    std::uint64_t shrinkingCircle = 0;
    std::vector<std::uint64_t> spawnedObjects;
    if (state.controllerValid)
    {
        state.spawnedListValid = ReadSpawnedObjects(state.qteController, state.spawnedQtes, spawnedObjects,
            state.spawnedCollectionType, state.spawnedCollectionLayout);
        state.spawnedCount = static_cast<std::int32_t>(spawnedObjects.size());
        if (!state.spawnedListValid)
            preparedAt_ = {};
    }

    // The WorkoutBehaviour controller exists before the minigame, but its
    // _spawnedQtes field can be null or point at an idle/non-collection object.
    // If that collection did not validate, use the overlay's live controller,
    // which owns the spawned QTE list while the Gym minigame is running.
    if (!state.spawnedListValid && state.overlayClassValid && state.qteControllerClassValid)
    {
        std::uint64_t staticFieldsOffset = 0;
        const std::uint64_t staticFields = ResolveOverlayStaticFields(overlayClass, qteControllerClass, staticFieldsOffset);

        if (!ShouldRead(generation))
            return finish(false);

        state.staticFields = staticFields;
        state.staticFieldsOffset = staticFieldsOffset;
        state.staticFieldsValid = Utils::valid_pointer(staticFields);

        if (state.staticFieldsValid)
        {
            std::uint64_t overlayController = 0;
            (void)mem.TryRead(staticFields + sdk::HideoutAreaQTEOverlay::QteController, overlayController, kGymReadMode);
            if (IsObjectOfClass(overlayController, qteControllerClass))
            {
                std::uint64_t overlaySpawnedQtes = 0;
                std::vector<std::uint64_t> overlaySpawnedObjects;
                std::string overlayCollectionType;
                std::string overlayCollectionLayout;
                const bool overlayListValid = ReadSpawnedObjects(overlayController, overlaySpawnedQtes,
                    overlaySpawnedObjects, overlayCollectionType, overlayCollectionLayout);
                if (overlayListValid && Utils::valid_pointer(overlaySpawnedQtes))
                {
                    state.qteController = overlayController;
                    state.controllerValid = true;
                    state.controllerResolver = "HideoutAreaQTEOverlay static field";
                    state.spawnedQtes = overlaySpawnedQtes;
                    spawnedObjects = std::move(overlaySpawnedObjects);
                    state.spawnedCount = static_cast<std::int32_t>(spawnedObjects.size());
                    state.spawnedCollectionType = std::move(overlayCollectionType);
                    state.spawnedCollectionLayout = std::move(overlayCollectionLayout);
                    state.spawnedListValid = true;
                }
            }
        }
    }

    state.listReadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phaseStarted).count();
    state.spawnedIdentity = spawnedObjects.empty() ? 0 : spawnedObjects.front();

    // Only the current spawned list can authorize a live QTE. A prefab, a
    // previous scan result, or an unrelated GOM component is not membership.
    if (!state.spawnedListValid || state.spawnedCount == 0)
    {
        ResetCircleTransformCache();
        ResetChildSearch();
        state.directObjectScanAttempted = false;
        state.directObjectScanCount = 0;
        state.circleResolver = state.spawnedListValid ? "No spawned QTE" : "Spawned list unavailable";
        return finish(false);
    }

    if (!ShouldRead(generation))
        return finish(false);

    bool matchedByName = false;
    bool matchedGameObjectComponent = false;
    bool matchedChildGameObject = false;
    phaseStarted = std::chrono::steady_clock::now();
    shrinkingCircle = FindShrinkingCircle(spawnedObjects, shrinkingCircleClass, state.spawnedClassNames,
        matchedByName, matchedGameObjectComponent, matchedChildGameObject, generation);
    state.componentResolveMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phaseStarted).count();
    state.childSearchStatus = childSearchStatus_;
    state.liveComponentCached = rootCircleCacheHit_;

    if (Utils::valid_pointer(shrinkingCircle) && shrinkingCircle == state.templateCircle)
    {
        shrinkingCircle = 0;
        state.circleResolver = "Rejected template action from live search";
    }
    else if (Utils::valid_pointer(shrinkingCircle))
    {
        state.circleResolver = matchedChildGameObject ? "spawnedQtes child GameObject" :
            matchedGameObjectComponent ? "spawnedQtes GameObject component" :
            matchedByName ? "spawnedQtes (class-name validation)" : "spawnedQtes (type-index class)";
    }
    else
    {
        state.circleResolver = "Searching spawned GameObject components";
    }

    if (!Utils::valid_pointer(shrinkingCircle))
    {
        ResetCircleTransformCache();
        state.autoClickStatus = "Spawned QTE present; resolving live component";
    }

    state.shrinkingCircle = shrinkingCircle;
    state.shrinkingCircleValid = Utils::valid_pointer(shrinkingCircle);

    if (!state.shrinkingCircleValid)
        return finish(true); // A live spawned object is still being resolved.

    float speed = 0.0f;
    GymVec2 successRange{};
    float minScale = 0.0f;
    std::int32_t targetInput = 0;
    std::uint64_t dynamicImage = 0;
    std::uint64_t dynamicInnerBorder = 0;
    std::uint64_t dynamicOuterBorder = 0;
    double successStartScale = 0.0;
    double successEndScale = 0.0;
    bool isSuccess = false;
    GymVec3 initialDynamicInnerScale{};
    GymVec3 initialDynamicOuterScale{};
    bool initialStateCached = false;
    phaseStarted = std::chrono::steady_clock::now();
    ScatterReadBatch circleRead(mem, kGymReadMode, "Gym live circle");
    bool queued = circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::Speed, speed);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::SuccessRange, successRange);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::MinScale, minScale);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::TargetInput, targetInput);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::DynamicCircleImage, dynamicImage);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::DynamicCircleInnerBorder, dynamicInnerBorder);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::DynamicCircleOuterBorder, dynamicOuterBorder);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::SuccessStartScale, successStartScale);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::SuccessEndScale, successEndScale);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::IsSuccess, isSuccess);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::InitialDynamicInnerScale, initialDynamicInnerScale);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::InitialDynamicOuterScale, initialDynamicOuterScale);
    queued &= circleRead.Add(shrinkingCircle + sdk::ShrinkingCircleQTE::InitialStateCached, initialStateCached);
    const bool circleFieldsRead = queued && circleRead.Execute();
    state.circleFieldsMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phaseStarted).count();
    if (circleFieldsRead)
    {
        state.speed = speed;
        state.successRange = successRange;
        state.minScale = minScale;
        state.targetInput = targetInput;
        state.dynamicCircleImage = dynamicImage;
        state.dynamicCircleInnerBorder = dynamicInnerBorder;
        state.dynamicCircleOuterBorder = dynamicOuterBorder;
        state.successStartScale = successStartScale;
        state.successEndScale = successEndScale;
        state.isSuccess = isSuccess;
        state.initialDynamicInnerScale = initialDynamicInnerScale;
        state.initialDynamicOuterScale = initialDynamicOuterScale;
        state.initialStateCached = initialStateCached;
    }
    else
    {
        ResetCircleTransformCache();
        state.autoClickStatus = "Live QTE fields could not be read";
        return finish(false);
    }

    (void)ResolveCircleTransform(shrinkingCircle, state.dynamicCircleInnerBorder, state.dynamicCircleImage, state);
    const auto scaleReadStarted = std::chrono::steady_clock::now();
    const bool scaleReadOk = state.transformAccessValid && ReadCachedCircleScale(state.circleScale);
    state.scaleReadMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - scaleReadStarted).count();
    if (scaleReadOk)
    {
        const float scale = state.circleScale.x;
        const auto scaleSampleTime = std::chrono::steady_clock::now();
        if (lastObservedCircle_ == shrinkingCircle && lastScaleSampleAt_ != std::chrono::steady_clock::time_point{})
            state.sampleIntervalMilliseconds = std::chrono::duration<double, std::milli>(scaleSampleTime - lastScaleSampleAt_).count();
        lastScaleSampleAt_ = scaleSampleTime;
        if (scaleMotionCircle_ != shrinkingCircle)
        {
            scaleMotionCircle_ = shrinkingCircle;
            scaleMotionReference_ = scale;
            lastCircleMotionAt_ = {};
        }
        else if (std::abs(scale - scaleMotionReference_) >= 0.0005f)
        {
            scaleMotionReference_ = scale;
            lastCircleMotionAt_ = scaleSampleTime;
        }
        state.circleScaleValid = std::isfinite(scale) && std::isfinite(state.circleScale.y) &&
                                 std::isfinite(state.circleScale.z) && scale > 0.0f && state.circleScale.y > 0.0f;
    }
    else if (state.transformAccessValid)
    {
        cachedTransformAccess_ = 0;
        cachedTransformData_ = 0;
        cachedTransformVertices_ = 0;
        cachedTransformIndex_ = -1;
        cachedScaleResolver_.clear();
        state.transformAccessValid = false;
    }

    // Membership establishes the live instance. Motion is diagnostic only.
    // Keep the inner-border scale used by the original timing calculation;
    // the outer-border probe does not silently replace that signal.
    state.workoutActive = true;

    float successMinimum = std::min(state.successRange.x, state.successRange.y);
    float successMaximum = std::max(state.successRange.x, state.successRange.y);
    const double calculatedMinimum = std::min(state.successStartScale, state.successEndScale);
    const double calculatedMaximum = std::max(state.successStartScale, state.successEndScale);
    const bool calculatedRangeValid = std::isfinite(calculatedMinimum) && std::isfinite(calculatedMaximum) &&
                                      calculatedMinimum > 0.0 && calculatedMaximum > calculatedMinimum &&
                                      calculatedMaximum < 10.0;
    if (calculatedRangeValid)
    {
        successMinimum = static_cast<float>(calculatedMinimum);
        successMaximum = static_cast<float>(calculatedMaximum);
        state.calculatedSuccessWindow = true;
    }
    const bool successRangeValid = std::isfinite(successMinimum) && std::isfinite(successMaximum) &&
                                   successMinimum > 0.0f && successMaximum > successMinimum;
    state.successWindowMinimum = successMinimum;
    state.successWindowMaximum = successMaximum;
    state.predictedSuccess = state.workoutActive && state.circleScaleValid && successRangeValid &&
                             state.circleScale.x >= successMinimum && state.circleScale.x <= successMaximum;
    if (!successRangeValid)
        state.autoClickStatus = "Invalid success window";
    else if (state.workoutActive && !state.predictedSuccess)
        state.autoClickStatus = "Waiting for success window";

    if (shrinkingCircle != lastObservedCircle_)
    {
        lastObservedCircle_ = shrinkingCircle;
        lastPredictedSuccess_ = false;
    }

    const bool autoClick = autoClickEnabled_.load(std::memory_order_acquire);
    const bool successRisingEdge = state.workoutActive && state.predictedSuccess && !lastPredictedSuccess_;

    if (autoClick && state.predictedSuccess && !inputDevice.IsConnected())
    {
        state.autoClickStatus = "Success window reached; input device disconnected";
    }
    else if (autoClick && successRisingEdge && ShouldRead(generation) && inputDevice.IsConnected())
    {
        state.autoClickStatus = "Sending input-device left click";
        const auto clickStarted = std::chrono::steady_clock::now();
        lastClickSampleAgeMilliseconds_ = std::chrono::duration<double, std::milli>(clickStarted - scaleReadStarted).count();
        state.clickAttempted = true;
        // Send down immediately, but give the game a longer pressed interval.
        lastAutoClickSucceeded_ = inputDevice.Click(InputMouseButton::Left, 35, 25);
        lastClickDurationMilliseconds_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - clickStarted).count();
        const std::string deviceName = inputDevice.GetConnectedName();
        if (lastAutoClickSucceeded_)
        {
            ++autoClickCount_;
            lastAutoClickEvent_ = "Left click sent at scale " + std::to_string(state.circleScale.x);
            state.autoClickStatus = deviceName + " left click sent";
        }
        else
        {
            lastAutoClickEvent_ = deviceName + " left click failed";
            state.autoClickStatus = lastAutoClickEvent_;
        }
        lastPredictedSuccess_ = true;
    }
    else if (autoClick && state.predictedSuccess)
    {
        state.autoClickStatus = "Success window already handled";
    }
    else if (!autoClick || !state.predictedSuccess)
    {
        lastPredictedSuccess_ = false;
    }

    // Optional probes run after a handled window (or with AutoPress disabled),
    // so they cannot delay the next sample while waiting to click.
    if ((!autoClick || lastPredictedSuccess_) &&
        (state.transformAccessValid || Utils::valid_pointer(state.dynamicCircleOuterBorder) ||
         Utils::valid_pointer(state.dynamicCircleImage)) &&
        (lastCircleSignalProbe_ == std::chrono::steady_clock::time_point{} ||
         std::chrono::steady_clock::now() - lastCircleSignalProbe_ >= std::chrono::milliseconds(100)))
    {
        lastCircleSignalProbe_ = std::chrono::steady_clock::now();
        cachedOuterCircleScaleValid_ = false;
        std::uint64_t outerNative = 0;
        if (Utils::valid_pointer(state.dynamicCircleOuterBorder) &&
            UnityTransform::TryResolveNative(state.dynamicCircleOuterBorder, outerNative, false))
        {
            cachedOuterCircleScaleValid_ = ProbeCircleScale(outerNative,
                UnityOffsets::TransformAccess_HierarchyOffset, UnityOffsets::TransformAccess_IndexOffset,
                UnityOffsets::Hierarchy_VerticesOffset, UnityOffsets::Hierarchy_IndicesOffset,
                cachedOuterCircleScale_);
        }

        const float outerScale = cachedOuterCircleScale_.x;
        if (cachedOuterCircleScaleValid_ && std::isfinite(outerScale))
        {
            if (outerScaleMotionReference_ == 0.0f || std::abs(outerScale - outerScaleMotionReference_) >= 0.0005f)
            {
                if (outerScaleMotionReference_ != 0.0f)
                    lastOuterScaleMotionAt_ = lastCircleSignalProbe_;
                outerScaleMotionReference_ = outerScale;
            }
        }
        else
        {
            outerScaleMotionReference_ = 0.0f;
            lastOuterScaleMotionAt_ = {};
        }

        cachedDynamicImageFillValid_ = false;
        cachedDynamicImageFill_ = 0.0f;
        float imageFill = 0.0f;
        if (Utils::valid_pointer(state.dynamicCircleImage) &&
            mem.TryRead(state.dynamicCircleImage + kUnityImageFillAmountOffset, imageFill, kGymReadMode) &&
            std::isfinite(imageFill) && imageFill >= 0.0f && imageFill <= 1.0f)
        {
            cachedDynamicImageFill_ = imageFill;
            cachedDynamicImageFillValid_ = true;
        }
    }
    else if (!state.transformAccessValid)
    {
        cachedOuterCircleScaleValid_ = false;
        cachedDynamicImageFillValid_ = false;
        lastCircleSignalProbe_ = {};
    }
    state.outerCircleScale = cachedOuterCircleScale_;
    state.outerCircleScaleValid = cachedOuterCircleScaleValid_;
    state.dynamicImageFill = cachedDynamicImageFill_;
    state.dynamicImageFillValid = cachedDynamicImageFillValid_;

    const auto recent = [](const std::chrono::steady_clock::time_point sample, const std::chrono::steady_clock::time_point now)
    {
        return sample != std::chrono::steady_clock::time_point{} && now - sample <= std::chrono::milliseconds(300);
    };
    const auto circleSampleTime = std::chrono::steady_clock::now();
    state.circleAnimating = recent(lastCircleMotionAt_, circleSampleTime) || recent(lastOuterScaleMotionAt_, circleSampleTime);
    state.qteCandidate = shrinkingCircle;
    state.qteCandidateValid = state.shrinkingCircleValid;

    return finish(state.workoutActive);
}

void Gym::RecordCircleTiming(GymSnapshot& state)
{
    const auto now = std::chrono::steady_clock::now();
    // A failed read is not despawn. Close only on a validated empty/different list.
    if (circleTiming_.identity && state.spawnedListValid && state.spawnedIdentity != circleTiming_.identity)
    {
        const auto& t = circleTiming_;
        const char* outcome = t.dispatches ? "Input sent; game outcome unverified" :
            t.attempts ? "Input dispatch failed" : !t.samples ? "No readable live scale" :
            !t.inside ? (t.skippedWindows ? "Window crossed between samples" : "No sample inside window") :
            !t.autoClickSeen ? "AutoPress disabled" : !t.connectedSeen ? "Input disconnected" : "Window seen; no input attempt";
        std::ostringstream report;
        report << std::fixed << std::setprecision(3)
            << "Circle #" << t.serial << ": " << outcome
            << " | root=0x" << std::hex << t.identity << " circle=0x" << t.circle << std::dec
            << " duration_ms=" << std::chrono::duration<double, std::milli>(now - t.started).count()
            << " first_scale_ms=" << t.firstResolvedMs << " polls=" << t.polls
            << " samples=" << t.samples << " inside=" << t.inside << " crossed=" << t.skippedWindows
            << " max_gap_ms=" << t.maxSampleGapMs << " max_update_ms=" << t.maxUpdateMs
            << " max_preparation_ms=" << t.maxPreparationMs << " max_list_ms=" << t.maxListReadMs
            << " max_component_ms=" << t.maxComponentResolveMs << " max_fields_ms=" << t.maxCircleFieldsMs
            << " max_scale_ms=" << t.maxScaleReadMs
            << " first_scale=" << t.firstScale << " last_scale=" << t.lastScale
            << " last_window=" << t.lastMin << ".." << t.lastMax
            << " attempts=" << t.attempts << " dispatches=" << t.dispatches
            << " click_scale=" << t.clickScale << " click_window=" << t.clickMin << ".." << t.clickMax
            << " unreadable_polls=" << t.readFailures << " raw_success_flag_seen=" << t.successFlagSeen;
        lastCircleTiming_ = report.str();
        if (kWriteDebugFiles && pendingCircleTiming_.size() < 128)
            pendingCircleTiming_.push_back(lastCircleTiming_);
        circleTiming_ = {};
    }
    if (!circleTiming_.identity && state.spawnedListValid && state.spawnedIdentity)
    {
        circleTiming_.identity = state.spawnedIdentity;
        circleTiming_.serial = ++circleTimingSerial_;
        circleTiming_.started = now - std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(state.updateMilliseconds));
    }
    if (circleTiming_.identity)
    {
        auto& t = circleTiming_;
        ++t.polls;
        t.autoClickSeen |= state.autoClickEnabled;
        t.connectedSeen |= state.inputDeviceConnected;
        t.maxUpdateMs = (std::max)(t.maxUpdateMs, state.updateMilliseconds);
        t.maxPreparationMs = (std::max)(t.maxPreparationMs, state.preparationMs);
        t.maxListReadMs = (std::max)(t.maxListReadMs, state.listReadMs);
        t.maxComponentResolveMs = (std::max)(t.maxComponentResolveMs, state.componentResolveMs);
        t.maxCircleFieldsMs = (std::max)(t.maxCircleFieldsMs, state.circleFieldsMs);
        t.maxScaleReadMs = (std::max)(t.maxScaleReadMs, state.scaleReadMs);
        if (state.shrinkingCircleValid)
        {
            t.circle = state.shrinkingCircle;
        }
        if (state.circleScaleValid)
        {
            if (t.samples == 0)
            {
                t.firstScale = state.circleScale.x;
                t.firstResolvedMs = std::chrono::duration<double, std::milli>(lastScaleSampleAt_ - t.started).count();
            }
            else
            {
                t.maxSampleGapMs = (std::max)(t.maxSampleGapMs, std::chrono::duration<double, std::milli>(lastScaleSampleAt_ - t.lastSample).count());
                const bool sameWindow = std::abs(t.lastMin - state.successWindowMinimum) < 0.00001f &&
                    std::abs(t.lastMax - state.successWindowMaximum) < 0.00001f;
                if (sameWindow && t.lastMax > t.lastMin && t.lastScale > t.lastMax && state.circleScale.x < t.lastMin)
                    ++t.skippedWindows;
            }
            ++t.samples;
            t.lastSample = lastScaleSampleAt_;
            t.lastScale = state.circleScale.x;
            t.lastMin = state.successWindowMinimum;
            t.lastMax = state.successWindowMaximum;
            t.inside += state.predictedSuccess ? 1 : 0;
            t.successFlagSeen |= state.isSuccess;
        }
        else
            ++t.readFailures;
        if (state.clickAttempted)
        {
            ++t.attempts;
            t.dispatches += state.lastAutoClickSucceeded ? 1 : 0;
            t.clickScale = state.circleScale.x;
            t.clickMin = state.successWindowMinimum;
            t.clickMax = state.successWindowMaximum;
        }
    }
    // Persist between circles only. Never do file I/O in the live sampling path.
    if (state.spawnedListValid && !state.spawnedIdentity && !pendingCircleTiming_.empty() &&
        (lastTimingFlush_ == std::chrono::steady_clock::time_point{} || now - lastTimingFlush_ >= std::chrono::seconds(1)))
    {
        lastTimingFlush_ = now;
        try
        {
            if (circleTimingLog_.empty())
            {
                const auto directory = std::filesystem::current_path() / "logs";
                std::filesystem::create_directories(directory);
                const auto id = std::chrono::system_clock::now().time_since_epoch().count();
                circleTimingLog_ = (directory / ("gym_timing_" + std::to_string(id) + ".txt")).string();
            }
            std::ofstream file(circleTimingLog_, std::ios::app);
            for (const auto& record : pendingCircleTiming_)
                file << record << '\n';
            file.flush();
            if (file.good())
                pendingCircleTiming_.clear();
        }
        catch (const std::exception&) { /* Retain pending summaries and retry while idle. */ }
    }
    state.lastCircleTiming = lastCircleTiming_;
    state.circleTimingLog = circleTimingLog_;
}

void Gym::Reset()
{
    generation_.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> snapshotLock(snapshotMutex_);
    snapshot_ = {};
}

void Gym::ResetWorkerState()
{
    circleTiming_ = {};
    circleTimingSerial_ = 0;
    pendingCircleTiming_.clear();
    lastCircleTiming_.clear();
    circleTimingLog_.clear();
    lastTimingFlush_ = {};
    preparedState_ = {};
    preparedAt_ = {};
    lastScaleSampleAt_ = {};
    lastClickSampleAgeMilliseconds_ = 0.0;
    lastClickDurationMilliseconds_ = 0.0;
    componentLinks_.clear();
    componentLinkTemplate_ = 0;
    componentLinkNative_ = 0;
    componentLinkAttempt_ = {};
    componentLinkStatus_.clear();
    componentLinkLog_.clear();
    lastHideoutScan_ = {};
    lastObjectListValid_ = false;
    lastObjectCount_ = 0;
    lastGameObjectManager_ = 0;
    cachedHideoutArea_ = 0;
    cachedHideoutRuntimeClass_ = 0;
    cachedHideoutClassName_.clear();
    lastObservedCircle_ = 0;
    scaleMotionCircle_ = 0;
    scaleMotionReference_ = 0.0f;
    lastCircleMotionAt_ = {};
    ResetChildSearch();
    ResetCircleTransformCache();
    autoClickCount_ = 0;
    lastDirectQteScan_ = {};
    lastDirectQteObjectCount_ = 0;
    lastPublishedSpawnedQtes_ = 0;
    qteDataDiagnosticsAt_ = {};
    qteDataDiagnosticsController_ = 0;
    qteDataDiagnosticsCount_ = 0;
    gymQteDataDiagnosticsCount_ = 0;
    quickTimeEventDiagnosticsCount_ = 0;
    qteDataDiagnosticsStatus_.clear();
    lastPredictedSuccess_ = false;
    lastAutoClickSucceeded_ = false;
    lastAutoClickEvent_.clear();
}

bool Gym::IsActive() const
{
    return GetSnapshot().workoutActive;
}

GymSnapshot Gym::GetSnapshot() const
{
    std::lock_guard<std::mutex> snapshotLock(snapshotMutex_);
    return snapshot_;
}

bool Gym::ShouldRead(std::uint64_t generation) const
{
    return generation_.load(std::memory_order_acquire) == generation &&
           runtimeActive_.load(std::memory_order_acquire) &&
           enabled_.load(std::memory_order_acquire) &&
           !overviewScanActive_.load(std::memory_order_acquire) &&
           !inRaid_.load(std::memory_order_acquire) &&
           dmaReady_.load(std::memory_order_acquire);
}

void Gym::PublishSnapshot(GymSnapshot snapshot, std::uint64_t generation)
{
    if (!ShouldRead(generation))
        return;

    std::lock_guard<std::mutex> snapshotLock(snapshotMutex_);
    if (ShouldRead(generation))
        snapshot_ = std::move(snapshot);
}

bool Gym::ResolveHideoutArea(GymSnapshot& state, std::uint64_t generation)
{
    const TarkovPointerSnapshot pointers = mem.GetTarkovPointerSnapshot();
    std::uint64_t gom = pointers.gameObjectManager;

    if (!Utils::valid_pointer(gom) && Utils::valid_pointer(pointers.unityPlayerBase))
        (void)mem.TryRead(pointers.unityPlayerBase + UnityOffsets::GameObjectManager, gom, kGymReadMode);

    const HideoutOverviewSnapshot overview = HIDEOUT_OVERVIEW.GetSnapshot();
    if (Utils::valid_pointer(overview.hideoutController))
    {
        state.hideoutScanAttempted = true;
        state.gameObjectManager = gom;
        state.gameObjectManagerValid = Utils::valid_pointer(gom);
        state.objectListValid = true;
        state.objectCount = 0;
        state.hideoutArea = overview.hideoutController;
        state.hideoutAreaValid = true;
        state.hideoutClassName = "HideoutController (saved Hideout scan)";
        state.locationScene = 0;
        state.hideoutController = overview.hideoutController;
        return true;
    }

    std::uint64_t cachedRuntimeClass = 0;
    if (Utils::valid_pointer(cachedHideoutArea_) && Utils::valid_pointer(cachedHideoutRuntimeClass_) &&
        mem.TryRead(cachedHideoutArea_, cachedRuntimeClass, kGymReadMode) && cachedRuntimeClass == cachedHideoutRuntimeClass_)
    {
        state.hideoutScanAttempted = true;
        state.gameObjectManager = gom;
        state.gameObjectManagerValid = Utils::valid_pointer(gom);
        state.objectListValid = lastObjectListValid_;
        state.objectCount = lastObjectCount_;
        state.hideoutArea = cachedHideoutArea_;
        state.hideoutAreaValid = true;
        state.hideoutClassName = cachedHideoutClassName_;
        return true;
    }

    cachedHideoutArea_ = 0;
    cachedHideoutRuntimeClass_ = 0;
    cachedHideoutClassName_.clear();

    const auto now = std::chrono::steady_clock::now();
    if (lastHideoutScan_ != std::chrono::steady_clock::time_point{} && now - lastHideoutScan_ < kHideoutScanInterval)
    {
        PublishLastHideoutScan(state);
        return false;
    }
    lastHideoutScan_ = now;

    lastGameObjectManager_ = gom;
    lastObjectListValid_ = false;
    lastObjectCount_ = 0;

    state.hideoutScanAttempted = true;
    state.gameObjectManager = gom;
    state.gameObjectManagerValid = Utils::valid_pointer(gom);

    if (!state.gameObjectManagerValid || !ShouldRead(generation))
        return false;

    PublishSnapshot(state, generation);

    cachedHideoutArea_ = FindHideoutBehaviour(gom, cachedHideoutClassName_, generation);
    if (Utils::valid_pointer(cachedHideoutArea_))
        (void)mem.TryRead(cachedHideoutArea_, cachedHideoutRuntimeClass_, kGymReadMode);
    state.objectListValid = lastObjectListValid_;
    state.objectCount = lastObjectCount_;
    state.hideoutArea = cachedHideoutArea_;
    state.hideoutAreaValid = Utils::valid_pointer(cachedHideoutArea_);
    state.hideoutClassName = cachedHideoutClassName_;
    return state.hideoutAreaValid;
}

std::uint64_t Gym::FindHideoutBehaviour(std::uint64_t gom, std::string& matchedClass, std::uint64_t generation)
{
    matchedClass.clear();

    if (!Utils::valid_pointer(gom) || !ShouldRead(generation))
        return 0;

    std::vector<std::uint64_t> gameObjects;
    if (!ReadGameObjects(gom, gameObjects, generation))
        return 0;

    lastObjectListValid_ = true;

    GymSnapshot progress{};
    PublishLastHideoutScan(progress);
    PublishSnapshot(progress, generation);

    std::unordered_map<std::uint64_t, std::string> classNames;
    classNames.reserve(256);

    const auto inspectObject = [&](std::uint64_t object) -> std::uint64_t
    {
        if (!Utils::valid_pointer(object))
            return 0;

        GymComponentArray components{};
        if (!mem.TryRead(object + UnityOffsets::GameObject_ComponentsOffset, components, kGymReadMode) ||
            !Utils::valid_pointer(components.entries) || components.size == 0 || components.size > 0x400)
        {
            return 0;
        }

        std::vector<GymComponentEntry> entries(static_cast<std::size_t>(components.size));
        if (!mem.Read(components.entries, entries.data(), entries.size() * sizeof(GymComponentEntry), kGymReadMode, "Gym Hideout components"))
            return 0;

        for (const GymComponentEntry& entry : entries)
        {
            if (!ShouldRead(generation) || !Utils::valid_pointer(entry.component))
                continue;

            std::uint64_t wrapper = 0;
            std::uint64_t behaviour = 0;
            std::uint64_t klass = 0;
            if (!mem.TryRead(entry.component + kEftComponentObjectClassOffset, wrapper, kGymReadMode) || !Utils::valid_pointer(wrapper) ||
                !mem.TryRead(wrapper + kObjectClassManagedBehaviourOffset, behaviour, kGymReadMode) || !Utils::valid_pointer(behaviour) ||
                !mem.TryRead(behaviour, klass, kGymReadMode) || !Utils::valid_pointer(klass))
            {
                continue;
            }

            auto classNameIt = classNames.find(klass);
            if (classNameIt == classNames.end())
                classNameIt = classNames.emplace(klass, ReadBehaviourClassName(behaviour)).first;

            const std::string& className = classNameIt->second;
            if (_stricmp(className.c_str(), "HideoutArea") == 0 ||
                _stricmp(className.c_str(), "HideoutController") == 0 ||
                _stricmp(className.c_str(), "HideoutAreaQTEOverlay") == 0)
            {
                matchedClass = className;
                return behaviour;
            }
        }

        return 0;
    };

    for (const std::uint64_t object : gameObjects)
    {
        if (!ShouldRead(generation) || lastObjectCount_ >= kMaxGameObjects)
            break;
        ++lastObjectCount_;
        const std::uint64_t behaviour = inspectObject(object);
        if (Utils::valid_pointer(behaviour))
            return behaviour;
    }

    progress = {};
    PublishLastHideoutScan(progress);
    PublishSnapshot(progress, generation);
    return 0;
}

bool Gym::ReadGameObjects(const std::uint64_t gom, std::vector<std::uint64_t>& gameObjects,
                          const std::uint64_t generation) const
{
    gameObjects.clear();
    if (!Utils::valid_pointer(gom) || !ShouldRead(generation))
        return false;

    std::uint64_t taggedBuckets = 0;
    std::uint32_t scaledMask = 0;
    std::uint32_t taggedListCount = 0;
    ScatterReadBatch headerRead(mem, kGymReadMode, "Gym GOM header");
    headerRead.Add(gom + UnityOffsets::GameObjectManager_BucketsOffset, taggedBuckets);
    headerRead.Add(gom + UnityOffsets::GameObjectManager_ScaledMaskOffset, scaledMask);
    headerRead.Add(gom + UnityOffsets::GameObjectManager_TaggedListCountOffset, taggedListCount);
    if (!headerRead.Execute())
        return false;

    const std::uint64_t bucketCount = (static_cast<std::uint64_t>(scaledMask) + 8) / 8;
    constexpr std::uint64_t kMaximumBuckets = 65536;
    if ((scaledMask & 7) != 0 || bucketCount > kMaximumBuckets || taggedListCount > bucketCount ||
        (taggedListCount != 0 && !Utils::valid_pointer(taggedBuckets)))
    {
        return false;
    }

    std::vector<std::uint64_t> listHeads;
    if (taggedListCount != 0)
    {
        std::vector<std::uint32_t> hashes(static_cast<std::size_t>(bucketCount));
        std::vector<std::uint64_t> heads(static_cast<std::size_t>(bucketCount));
        ScatterReadBatch bucketRead(mem, kGymReadMode, "Gym GOM tagged buckets");
        for (std::uint64_t index = 0; index < bucketCount; ++index)
        {
            const std::uint64_t bucket = taggedBuckets + index * UnityOffsets::TaggedBucket_Stride;
            bucketRead.Add(bucket + UnityOffsets::TaggedBucket_HashOffset, hashes[static_cast<std::size_t>(index)]);
            bucketRead.Add(bucket + UnityOffsets::TaggedBucket_ListHeadOffset, heads[static_cast<std::size_t>(index)]);
        }
        if (!bucketRead.Execute())
            return false;

        for (std::size_t index = 0; index < heads.size(); ++index)
        {
            if (hashes[index] < 0xFFFFFFFEu && Utils::valid_pointer(heads[index]) &&
                std::find(listHeads.begin(), listHeads.end(), heads[index]) == listHeads.end())
            {
                listHeads.push_back(heads[index]);
            }
        }
    }
    listHeads.push_back(gom + UnityOffsets::GameObjectManager_UntaggedOffset);

    std::unordered_set<std::uint64_t> visitedNodes;
    std::unordered_set<std::uint64_t> visitedObjects;
    visitedNodes.reserve(4096);
    visitedObjects.reserve(4096);
    gameObjects.reserve(4096);

    for (const std::uint64_t head : listHeads)
    {
        std::uint64_t current = 0;
        if (!mem.TryRead(head + UnityOffsets::ListHead_NextOffset, current, kGymReadMode))
            continue;

        while (ShouldRead(generation) && Utils::valid_pointer(current) && current != head &&
               gameObjects.size() < static_cast<std::size_t>(kMaxGameObjects) &&
               visitedNodes.emplace(current).second)
        {
            std::uint64_t next = 0;
            std::uint64_t object = 0;
            ScatterReadBatch nodeRead(mem, kGymReadMode, "Gym GOM list node");
            nodeRead.Add(current + UnityOffsets::BaseObject_NextObjectLinkOffset, next);
            nodeRead.Add(current + UnityOffsets::BaseObject_ObjectOffset, object);
            if (!nodeRead.Execute())
                break;

            if (Utils::valid_pointer(object) && visitedObjects.emplace(object).second)
                gameObjects.push_back(object);
            current = next;
        }
    }

    return !gameObjects.empty();
}

std::string Gym::ReadBehaviourClassName(std::uint64_t behaviour) const
{
    if (!Utils::valid_pointer(behaviour))
        return {};

    std::uint64_t klass = 0;
    std::uint64_t namePointer = 0;
    if (!mem.TryRead(behaviour, klass, kGymReadMode) || !Utils::valid_pointer(klass) ||
        !mem.TryRead(klass + 0x10, namePointer, kGymReadMode) || !Utils::valid_pointer(namePointer))
    {
        return {};
    }

    return mem.readString(namePointer, 64, kGymReadMode);
}

void Gym::PublishLastHideoutScan(GymSnapshot& state) const
{
    state.hideoutScanAttempted = lastHideoutScan_ != std::chrono::steady_clock::time_point{};
    state.gameObjectManager = lastGameObjectManager_;
    state.gameObjectManagerValid = Utils::valid_pointer(lastGameObjectManager_);
    state.objectListValid = lastObjectListValid_;
    state.objectCount = lastObjectCount_;
}

std::uint64_t Gym::ResolveTypeInfoTable() const
{
    const auto pointers = mem.GetTarkovPointerSnapshot();
    const std::uint64_t gameAssembly = pointers.gameAssemblyBase;

    if (!Utils::valid_pointer(gameAssembly))
        return 0;

    std::uint64_t typeInfoTable = 0;
    (void)mem.TryRead(gameAssembly + sdk::Runtime::TypeInfoTableRva, typeInfoTable, kGymReadMode);

    if (!Utils::valid_pointer(typeInfoTable))
        return 0;

    return typeInfoTable;
}

std::uint64_t Gym::ResolveClass(std::uint64_t typeInfoTable, std::uint64_t typeIndex, const char* expectedName) const
{
    if (!Utils::valid_pointer(typeInfoTable) || typeIndex >= 65536)
        return 0;

    const std::uint64_t entryAddress = typeInfoTable + typeIndex * sizeof(std::uint64_t);
    std::uint64_t klass = 0;
    (void)mem.TryRead(entryAddress, klass, kGymReadMode);

    if (!Utils::valid_pointer(klass))
        return 0;

    std::uint64_t namePointer = 0;
    if (!mem.TryRead(klass + sdk::Runtime::Il2CppClassLayout::Name, namePointer, kGymReadMode) ||
        !Utils::valid_pointer(namePointer) || mem.readString(namePointer, 64, kGymReadMode) != expectedName)
    {
        return 0;
    }
    return klass;
}

std::uint64_t Gym::ResolveOverlayStaticFields(std::uint64_t overlayClass, std::uint64_t qteControllerClass,
                                              std::uint64_t& resolvedOffset) const
{
    resolvedOffset = 0;

    if (!Utils::valid_pointer(overlayClass))
        return 0;

    std::uint64_t fallbackStaticFields = 0;
    (void)mem.TryRead(overlayClass + sdk::Runtime::Il2CppClassStaticFields, fallbackStaticFields, kGymReadMode);

    if (Utils::valid_pointer(fallbackStaticFields))
    {
        std::uint64_t controller = 0;
        (void)mem.TryRead(fallbackStaticFields + sdk::HideoutAreaQTEOverlay::QteController, controller, kGymReadMode);
        if (IsObjectOfClass(controller, qteControllerClass))
        {
            resolvedOffset = sdk::Runtime::Il2CppClassStaticFields;
            return fallbackStaticFields;
        }
    }

    if (!Utils::valid_pointer(qteControllerClass))
        return 0;

    for (std::uint64_t offset = 0x80; offset <= 0xE0; offset += 0x08)
    {
        if (offset == sdk::Runtime::Il2CppClassStaticFields)
            continue;

        std::uint64_t staticFields = 0;
        std::uint64_t controller = 0;
        (void)mem.TryRead(overlayClass + offset, staticFields, kGymReadMode);

        if (!Utils::valid_pointer(staticFields))
            continue;

        (void)mem.TryRead(staticFields + sdk::HideoutAreaQTEOverlay::QteController, controller, kGymReadMode);

        if (!IsObjectOfClass(controller, qteControllerClass))
            continue;

        resolvedOffset = offset;
        return staticFields;
    }

    if (Utils::valid_pointer(fallbackStaticFields))
    {
        resolvedOffset = sdk::Runtime::Il2CppClassStaticFields;
        return fallbackStaticFields;
    }

    return 0;
}

std::uint64_t Gym::ResolveCircleFromQteTemplates(const std::uint64_t controller, const std::uint64_t expectedClass,
                                                 GymSnapshot& state) const
{
    state.qteTemplateStatus.clear();
    state.qteTemplateCount = 0;
    state.qteTemplateCircleActions = 0;
    if (!Utils::valid_pointer(controller))
    {
        state.qteTemplateStatus = "QTEController instance unavailable";
        return 0;
    }
    if (!Utils::valid_pointer(expectedClass))
    {
        state.qteTemplateStatus = "ShrinkingCircleQTE class unresolved";
        return 0;
    }
    if (sdk::QTEController::QteTemplates == 0)
    {
        state.qteTemplateStatus = "_qteTemplates offset not loaded";
        return 0;
    }

    std::uint64_t templates = 0;
    std::int32_t count = 0;
    ScatterReadBatch header(mem, kGymReadMode, "Gym QTE templates");
    if (!header.Add(controller + sdk::QTEController::QteTemplates, templates) || !header.Execute())
    {
        state.qteTemplateStatus = "_qteTemplates field read failed";
        return 0;
    }
    if (!Utils::valid_pointer(templates))
    {
        state.qteTemplateStatus = "_qteTemplates is null or invalid";
        return 0;
    }
    if (!mem.TryRead(templates + 0x18, count, kGymReadMode))
    {
        state.qteTemplateStatus = "QTE template array length unreadable";
        return 0;
    }
    if (count < 0 || count > 32)
    {
        state.qteTemplateStatus = "QTE template array length implausible: " + std::to_string(count);
        return 0;
    }
    state.qteTemplateCount = count;
    if (count == 0)
    {
        state.qteTemplateStatus = "No template entries";
        return 0;
    }

    struct QteTemplateEntry { std::int32_t type{}; std::int32_t padding{}; std::uint64_t action{}; };
    std::vector<QteTemplateEntry> entries(static_cast<std::size_t>(count));
    if (!mem.Read(templates + 0x20, entries.data(), entries.size() * sizeof(QteTemplateEntry),
                  kGymReadMode, "Gym QTE template entries"))
    {
        state.qteTemplateStatus = "Template entries unreadable";
        return 0;
    }

    std::vector<std::uint64_t> actions;
    std::vector<std::int32_t> actionTypes;
    for (const QteTemplateEntry& entry : entries)
    {
        if (!Utils::valid_pointer(entry.action))
            continue;
        ++state.qteTemplateCircleActions;
        actions.push_back(entry.action);
        actionTypes.push_back(entry.type);
    }
    if (actions.empty())
    {
        state.qteTemplateStatus = "Template array has no action pointers";
        return 0;
    }

    std::vector<std::uint64_t> classes(actions.size());
    ScatterReadBatch classesRead(mem, kGymReadMode, "Gym QTE template action classes");
    for (std::size_t index = 0; index < actions.size(); ++index)
        (void)classesRead.Add(actions[index], classes[index]);
    (void)classesRead.Execute();
    std::string observedActions;
    bool circleTemplateMatched = false;
    for (std::size_t index = 0; index < actions.size(); ++index)
    {
        const std::string className = classes[index] == expectedClass ? "ShrinkingCircleQTE" : ReadBehaviourClassName(actions[index]);
        if (!observedActions.empty())
            observedActions += ", ";
        observedActions += "type=" + std::to_string(actionTypes[index]) + ":" +
            (className.empty() ? "unknown" : className);
        if (classes[index] == expectedClass)
        {
            circleTemplateMatched = true;
            std::uint64_t dynamicImage = 0;
            std::uint64_t innerBorder = 0;
            float speed = 0.0f;
            GymVec2 successRange{};
            ScatterReadBatch liveFields(mem, kGymReadMode, "Gym QTE template live validation");
            (void)liveFields.Add(actions[index] + sdk::ShrinkingCircleQTE::DynamicCircleImage, dynamicImage);
            (void)liveFields.Add(actions[index] + sdk::ShrinkingCircleQTE::DynamicCircleInnerBorder, innerBorder);
            (void)liveFields.Add(actions[index] + sdk::ShrinkingCircleQTE::Speed, speed);
            (void)liveFields.Add(actions[index] + sdk::ShrinkingCircleQTE::SuccessRange, successRange);
            if (liveFields.Execute() && Utils::valid_pointer(dynamicImage) && Utils::valid_pointer(innerBorder) &&
                std::isfinite(speed) && speed > 0.0f && std::isfinite(successRange.x) &&
                std::isfinite(successRange.y) && successRange.x > 0.0f && successRange.y > 0.0f)
            {
                state.qteTemplateStatus = "Template fields readable (not a live instance); " + observedActions;
                return actions[index];
            }
            state.qteTemplateStatus = "ShrinkingCircleQTE template matched, fields unavailable; " + observedActions;
        }
    }

    if (!circleTemplateMatched)
        state.qteTemplateStatus = "Read " + std::to_string(count) + " entries; actions: " + observedActions;
    return 0;
}

void Gym::ReadQteDataDiagnostics(const std::uint64_t controller, GymSnapshot& state) const
{
    state.qteDataCount = 0;
    state.gymQteDataCount = 0;
    state.quickTimeEventCount = 0;
    state.qteDataStatus.clear();
    if (!Utils::valid_pointer(controller) || sdk::QTEController::QteDatas == 0)
    {
        state.qteDataStatus = "Controller or _qteDatas offset unavailable";
        return;
    }

    std::uint64_t collection = 0;
    if (!mem.TryRead(controller + sdk::QTEController::QteDatas, collection, kGymReadMode) ||
        !Utils::valid_pointer(collection))
    {
        state.qteDataStatus = "_qteDatas is null or unreadable";
        return;
    }

    const std::string collectionType = ReadBehaviourClassName(collection);
    if (_stricmp(collectionType.c_str(), "List`1") != 0)
    {
        state.qteDataStatus = "_qteDatas type=" + (collectionType.empty() ? "unknown" : collectionType) + " (not List<T>)";
        return;
    }

    std::uint64_t array = 0;
    std::int32_t count = 0;
    if (!mem.TryRead(collection + 0x10, array, kGymReadMode) ||
        !mem.TryRead(collection + 0x18, count, kGymReadMode) || count < 0 || count > 64 ||
        (count > 0 && !Utils::valid_pointer(array)))
    {
        state.qteDataStatus = "_qteDatas List<T> header invalid";
        return;
    }

    state.qteDataCount = count;
    if (count == 0)
    {
        state.qteDataStatus = "_qteDatas List<T> is empty";
        return;
    }

    std::vector<std::uint64_t> data(static_cast<std::size_t>(count));
    if (!mem.Read(array + 0x20, data.data(), data.size() * sizeof(std::uint64_t), kGymReadMode, "Gym QTE data list"))
    {
        state.qteDataStatus = "_qteDatas entries unreadable";
        return;
    }

    struct DataFields { std::int32_t activityType{}; std::uint32_t padding{}; std::uint64_t events{}; };
    std::vector<DataFields> fields(data.size());
    ScatterReadBatch dataRead(mem, kGymReadMode, "Gym QTE data fields");
    for (std::size_t index = 0; index < data.size(); ++index)
    {
        if (!Utils::valid_pointer(data[index]))
            continue;
        (void)dataRead.Add(data[index] + sdk::QteData::ActivityType, fields[index].activityType);
        (void)dataRead.Add(data[index] + sdk::QteData::QuickTimeEvents, fields[index].events);
    }
    (void)dataRead.Execute();

    std::vector<std::int32_t> eventCounts(data.size());
    ScatterReadBatch eventCountRead(mem, kGymReadMode, "Gym QTE event counts");
    for (std::size_t index = 0; index < data.size(); ++index)
        if (Utils::valid_pointer(fields[index].events))
            (void)eventCountRead.Add(fields[index].events + 0x18, eventCounts[index]);
    (void)eventCountRead.Execute();

    std::string descriptions;
    for (std::size_t index = 0; index < fields.size(); ++index)
    {
        if (!Utils::valid_pointer(data[index]))
            continue;
        if (fields[index].activityType == 0)
            ++state.gymQteDataCount;
        if (eventCounts[index] > 0 && eventCounts[index] <= 128)
            state.quickTimeEventCount += eventCounts[index];
        if (!descriptions.empty())
            descriptions += ", ";
        descriptions += "type=" + std::to_string(fields[index].activityType) +
            "/events=" + std::to_string(eventCounts[index]);
    }
    state.qteDataStatus = "List<T> " + std::to_string(count) + ": " + descriptions;
}

std::uint64_t Gym::ResolveQteControllerFromHideoutScan(GymSnapshot& state) const
{
    const HideoutOverviewSnapshot overview = HIDEOUT_OVERVIEW.GetSnapshot();
    state.locationScene = 0;
    state.hideoutController = overview.hideoutController;
    if (!Utils::valid_pointer(state.hideoutController))
    {
        state.controllerResolver = "Waiting for a saved HideoutController scan";
        return 0;
    }
    state.hideoutArea = 0;
    state.hideoutAreaValid = false;

    std::uint64_t dictionary = 0;
    std::int32_t entryCount = 0;
    std::uint64_t entriesArray = 0;
    if (!mem.TryRead(state.hideoutController + sdk::HideoutController::Areas, dictionary, kGymReadMode) ||
        !Utils::valid_pointer(dictionary) ||
        !mem.TryRead(dictionary + 0x20, entryCount, kGymReadMode) || entryCount <= 0 || entryCount > 128 ||
        !mem.TryRead(dictionary + 0x18, entriesArray, kGymReadMode) || !Utils::valid_pointer(entriesArray))
    {
        state.controllerResolver = "HideoutController _areas dictionary unavailable";
        return 0;
    }

    std::vector<GymHideoutDictionaryEntry> entries(static_cast<std::size_t>(entryCount));
    if (!mem.Read(entriesArray + 0x20, entries.data(), entries.size() * sizeof(GymHideoutDictionaryEntry),
                  kGymReadMode, "Gym Hideout areas"))
    {
        state.controllerResolver = "Could not read HideoutController _areas entries";
        return 0;
    }

    for (const GymHideoutDictionaryEntry& entry : entries)
    {
        if (entry.hashCode < 0 || entry.key != kGymAreaType || !Utils::valid_pointer(entry.value))
            continue;

        state.hideoutArea = entry.value;
        state.hideoutAreaValid = true;
        std::uint64_t areaTemplate = 0;
        std::uint64_t areaBehaviour = 0;
        std::uint64_t qteController = 0;
        if (!mem.TryRead(entry.value + sdk::HideoutArea::AreaTemplate, areaTemplate, kGymReadMode) ||
            !Utils::valid_pointer(areaTemplate))
        {
            state.controllerResolver = "Gym _areaTemplate unavailable";
            return 0;
        }
        if (!mem.TryRead(areaTemplate + sdk::AreaTemplate::AreaBehaviour, areaBehaviour, kGymReadMode) ||
            !Utils::valid_pointer(areaBehaviour))
        {
            state.controllerResolver = "Gym AreaBehaviour unavailable";
            return 0;
        }

        state.workoutBehaviour = areaBehaviour;
        if (_stricmp(ReadBehaviourClassName(areaBehaviour).c_str(), "WorkoutBehaviour") != 0)
        {
            state.controllerResolver = "Gym AreaBehaviour class mismatch";
            return 0;
        }
        if (!mem.TryRead(areaBehaviour + sdk::WorkoutBehaviour::QteController, qteController, kGymReadMode) ||
            !Utils::valid_pointer(qteController))
        {
            state.controllerResolver = "WorkoutBehaviour _qteController unavailable";
            return 0;
        }
        if (!IsObjectOfClass(qteController, state.qteControllerClass) &&
            _stricmp(ReadBehaviourClassName(qteController).c_str(), "QTEController") != 0)
        {
            state.controllerResolver = "Gym _qteController class mismatch";
            return 0;
        }
        return qteController;
    }

    state.controllerResolver = "Gym area (key 23) missing from _areas";
    return 0;
}

bool Gym::IsObjectOfClass(std::uint64_t object, std::uint64_t expectedClass) const
{
    if (!Utils::valid_pointer(object) ||
        !Utils::valid_pointer(expectedClass))
    {
        return false;
    }

    std::uint64_t runtimeClass = 0;
    (void)mem.TryRead(object, runtimeClass, kGymReadMode);

    return runtimeClass == expectedClass;
}

bool Gym::ReadSpawnedObjects(const std::uint64_t controller, std::uint64_t& collection,
                             std::vector<std::uint64_t>& objects, std::string& collectionType,
                             std::string& collectionLayout) const
{
    collection = 0;
    objects.clear();
    collectionType.clear();
    collectionLayout.clear();

    if (!Utils::valid_pointer(controller))
        return false;

    if (!mem.TryRead(controller + sdk::QTEController::SpawnedQtes, collection, kGymReadMode) ||
        !Utils::valid_pointer(collection))
    {
        return false;
    }

    collectionType = ReadBehaviourClassName(collection);
    std::string lowerType = collectionType;
    std::transform(lowerType.begin(), lowerType.end(), lowerType.begin(),
                   [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });

    const auto readArray = [&](const std::uint64_t array, const std::int32_t start, const std::int32_t count)
    {
        if (count == 0)
            return true;
        if (!Utils::valid_pointer(array) || start < 0 || count < 0 || count > kMaxSpawnedQtes)
            return false;

        std::int32_t arrayCount = 0;
        if (!mem.TryRead(array + 0x18, arrayCount, kGymReadMode) || arrayCount <= 0 || arrayCount > 4096 ||
            start >= arrayCount || count > arrayCount)
        {
            return false;
        }

        std::vector<std::uint64_t> values(static_cast<std::size_t>(count));
        const std::int32_t firstRun = (std::min)(count, arrayCount - start);
        if (firstRun > 0 &&
            !mem.Read(array + 0x20 + static_cast<std::uint64_t>(start) * sizeof(std::uint64_t),
                      values.data(), static_cast<std::size_t>(firstRun) * sizeof(std::uint64_t),
                      kGymReadMode, "Gym spawned collection"))
        {
            return false;
        }
        const std::int32_t wrapped = count - firstRun;
        if (wrapped > 0 &&
            !mem.Read(array + 0x20, values.data() + firstRun,
                      static_cast<std::size_t>(wrapped) * sizeof(std::uint64_t),
                      kGymReadMode, "Gym spawned collection wrap"))
        {
            return false;
        }
        for (const std::uint64_t value : values)
            if (Utils::valid_pointer(value))
                objects.push_back(value);
        return true;
    };

    const auto readList = [&]()
    {
        std::uint64_t array = 0;
        std::int32_t count = 0;
        ScatterReadBatch listRead(mem, kGymReadMode, "Gym spawned list header");
        if (!listRead.Add(collection + 0x10, array) || !listRead.Add(collection + 0x18, count) ||
            !listRead.Execute() || count < 0 || count > kMaxSpawnedQtes)
        {
            return false;
        }
        collectionLayout = "List<T>";
        return readArray(array, 0, count);
    };

    const auto readQueue = [&]()
    {
        std::uint64_t array = 0;
        std::int32_t head = 0;
        std::int32_t count = 0;
        if (!mem.TryRead(collection + 0x10, array, kGymReadMode) ||
            !mem.TryRead(collection + 0x18, head, kGymReadMode) ||
            !mem.TryRead(collection + 0x20, count, kGymReadMode) || count < 0 || count > kMaxSpawnedQtes)
        {
            return false;
        }
        collectionLayout = "Queue<T>";
        return readArray(array, head, count);
    };

    const auto readHashSet = [&]()
    {
        std::uint64_t slots = 0;
        std::int32_t count = 0;
        std::int32_t lastIndex = 0;
        if (!mem.TryRead(collection + 0x18, slots, kGymReadMode) ||
            !mem.TryRead(collection + 0x20, count, kGymReadMode) ||
            !mem.TryRead(collection + 0x24, lastIndex, kGymReadMode) ||
            count < 0 || count > kMaxSpawnedQtes || lastIndex < 0 || lastIndex > 256 || count > lastIndex)
        {
            return false;
        }
        collectionLayout = "HashSet<T>";
        if (count == 0)
            return true;

        struct Slot { std::int32_t hashCode{}; std::int32_t next{}; std::uint64_t value{}; };
        if (!Utils::valid_pointer(slots))
            return false;
        std::int32_t arrayCount = 0;
        if (!mem.TryRead(slots + 0x18, arrayCount, kGymReadMode) || arrayCount < lastIndex || arrayCount > 4096)
            return false;
        std::vector<Slot> values(static_cast<std::size_t>(lastIndex));
        if (!mem.Read(slots + 0x20, values.data(), values.size() * sizeof(Slot), kGymReadMode,
                      "Gym spawned HashSet slots"))
        {
            return false;
        }
        for (const Slot& slot : values)
            if (slot.hashCode >= 0 && Utils::valid_pointer(slot.value))
                objects.push_back(slot.value);
        return true;
    };

    if (lowerType.find("hashset") != std::string::npos)
        return readHashSet();
    if (lowerType.find("queue") != std::string::npos)
        return readQueue();
    if (lowerType.find("list") != std::string::npos)
        return readList();

    std::int32_t listCount = -1;
    std::int32_t alternateCount = -1;
    (void)mem.TryRead(collection + 0x18, listCount, kGymReadMode);
    (void)mem.TryRead(collection + 0x20, alternateCount, kGymReadMode);
    if (alternateCount > 0 && alternateCount <= kMaxSpawnedQtes)
    {
        if (readHashSet())
            return true;
        objects.clear();
        if (readQueue())
            return true;
    }
    if (listCount >= 0 && listCount <= kMaxSpawnedQtes)
        return readList();

    collectionLayout = "unrecognized";
    return false;
}

std::uint64_t Gym::FindShrinkingCircle(const std::vector<std::uint64_t>& objects,
                                       const std::uint64_t shrinkingCircleClass,
                                       std::string& observedClasses, bool& matchedByName,
                                       bool& matchedGameObjectComponent, bool& matchedChildGameObject,
                                       const std::uint64_t generation)
{
    rootCircleCacheHit_ = false;
    observedClasses.clear();
    matchedByName = false;
    matchedGameObjectComponent = false;
    matchedChildGameObject = false;

    if (objects.empty())
        return 0;

    for (const std::uint64_t object : objects)
    {
        if (!Utils::valid_pointer(object))
            continue;

        if (IsObjectOfClass(object, shrinkingCircleClass))
            return object;

        const std::string className = ReadBehaviourClassName(object);
        if (!className.empty())
        {
            if (!observedClasses.empty())
                observedClasses += ", ";
            observedClasses += className;
        }
        if (_stricmp(className.c_str(), "ShrinkingCircleQTE") == 0)
        {
            matchedByName = true;
            return object;
        }
        if (_stricmp(className.c_str(), "GameObject") == 0)
        {
            std::uint64_t nativeGameObject = 0;
            if (!mem.TryRead(object + UnityOffsets::ManagedObject_NativePointerOffset, nativeGameObject, kGymReadMode) ||
                !Utils::valid_pointer(nativeGameObject))
                continue;

            if (childSearchRoot_ != nativeGameObject)
            {
                ResetChildSearch();
                childSearchRoot_ = nativeGameObject;
            }
            if (Utils::valid_pointer(rootCircle_) && Utils::valid_pointer(rootCircleNative_))
            {
                std::uint64_t klass = 0, native = 0, owner48 = 0, owner30 = 0;
                ScatterReadBatch validate(mem, kGymReadMode, "Gym live component validation");
                const bool queued = validate.Add(rootCircle_, klass) &&
                    validate.Add(rootCircle_ + UnityOffsets::ManagedObject_NativePointerOffset, native) &&
                    validate.Add(rootCircleNative_ + 0x48, owner48) && validate.Add(rootCircleNative_ + 0x30, owner30);
                if (queued && validate.Execute() && klass == shrinkingCircleClass && native == rootCircleNative_ &&
                    (owner48 == nativeGameObject || owner30 == nativeGameObject))
                {
                    rootCircleCacheHit_ = true;
                    matchedGameObjectComponent = true;
                    return rootCircle_;
                }
                rootCircle_ = 0;
                rootCircleNative_ = 0;
                rootComponentsInspected_ = false;
                ResetCircleTransformCache();
            }
            if (!rootComponentsInspected_)
            {
                std::int32_t objectsScanned = 0;
                const std::uint64_t behaviour = FindShrinkingCircleBehaviour({ nativeGameObject }, shrinkingCircleClass, objectsScanned, generation, &rootComponentClasses_);
                rootComponentsInspected_ = true;
                if (Utils::valid_pointer(behaviour))
                {
                    rootCircle_ = behaviour;
                    (void)mem.TryRead(behaviour + UnityOffsets::ManagedObject_NativePointerOffset, rootCircleNative_, kGymReadMode);
                    // Retry discovery if the cache cannot be validated on the next tick.
                    rootComponentsInspected_ = false;
                    matchedGameObjectComponent = true;
                    return behaviour;
                }
            }
            observedClasses += rootComponentClasses_.empty() ? " -> no readable components" : " -> " + rootComponentClasses_;
            const std::uint64_t childBehaviour = FindShrinkingCircleInChildren(nativeGameObject, shrinkingCircleClass, generation);
            if (Utils::valid_pointer(childBehaviour))
            {
                matchedChildGameObject = true;
                return childBehaviour;
            }
        }
    }

    return 0;
}

void Gym::ResetChildSearch()
{
    childSearchRoot_ = 0;
    childSearchCircle_ = 0;
    rootCircle_ = 0;
    rootCircleNative_ = 0;
    rootCircleCacheHit_ = false;
    rootComponentsInspected_ = false;
    rootComponentClasses_.clear();
    childSearchNodes_.clear();
    childSearchVisited_.clear();
    childSearchCursor_ = 0;
    childSearchRestart_ = {};
    childSearchStatus_.clear();
}

std::uint64_t Gym::FindShrinkingCircleInChildren(const std::uint64_t nativeRoot, const std::uint64_t shrinkingCircleClass,
                                                 const std::uint64_t generation)
{
    if (!Utils::valid_pointer(nativeRoot) || !ShouldRead(generation))
        return 0;
    if (IsObjectOfClass(childSearchCircle_, shrinkingCircleClass))
        return childSearchCircle_;
    childSearchCircle_ = 0;

    const auto now = std::chrono::steady_clock::now();
    if (childSearchNodes_.empty() || childSearchCursor_ >= childSearchNodes_.size())
    {
        if (childSearchRestart_ != std::chrono::steady_clock::time_point{} && now - childSearchRestart_ < std::chrono::milliseconds(250))
            return 0;
        childSearchNodes_.clear();
        childSearchVisited_.clear();
        childSearchNodes_.push_back({ nativeRoot, 0 });
        childSearchVisited_.insert(nativeRoot);
        childSearchCursor_ = 0;
        childSearchRestart_ = now;
    }

    constexpr std::size_t kMaxChildObjects = 64;
    constexpr std::int32_t kMaxChildDepth = 6;
    std::vector<ChildSearchNode> workNodes;
    for (std::int32_t work = 0; work < 3 && childSearchCursor_ < childSearchNodes_.size() && ShouldRead(generation); ++work)
        workNodes.push_back(childSearchNodes_[childSearchCursor_++]);

    std::vector<std::uint64_t> childGameObjects;
    for (const ChildSearchNode& node : workNodes)
        if (node.depth > 0)
            childGameObjects.push_back(node.gameObject);
    if (!childGameObjects.empty())
    {
        std::int32_t objectsScanned = 0;
        const std::uint64_t behaviour = FindShrinkingCircleBehaviour(childGameObjects, shrinkingCircleClass, objectsScanned, generation);
        if (Utils::valid_pointer(behaviour))
        {
            childSearchCircle_ = behaviour;
            childSearchStatus_ = "Found on child GameObject";
            return behaviour;
        }
    }

    for (const ChildSearchNode& node : workNodes)
    {
        if (node.depth >= kMaxChildDepth || childSearchNodes_.size() >= kMaxChildObjects)
            continue;

        std::uint64_t components = 0;
        std::uint64_t componentCount = 0;
        if (!mem.TryRead(node.gameObject + UnityOffsets::GameObject_ComponentsOffset, components, kGymReadMode) ||
            !mem.TryRead(node.gameObject + UnityOffsets::GameObject_ComponentCountOffset, componentCount, kGymReadMode) ||
            !Utils::valid_pointer(components) || componentCount == 0 || componentCount > 64)
            continue;

        std::uint64_t transform = 0;
        constexpr std::uint64_t entryLayouts[][2] = { { 0x10, 0x08 }, { 0x18, 0x10 } };
        for (const auto& layout : entryLayouts)
        {
            for (std::uint64_t index = 0; index < (std::min)(componentCount, std::uint64_t{ 4 }); ++index)
            {
                std::uint64_t candidate = 0;
                std::uint64_t owner = 0;
                if (!mem.TryRead(components + index * layout[0] + layout[1], candidate, kGymReadMode) ||
                    !Utils::valid_pointer(candidate))
                    continue;
                if ((mem.TryRead(candidate + UnityOffsets::Transform_GameObjectOffset, owner, kGymReadMode) && owner == node.gameObject) ||
                    (mem.TryRead(candidate + 0x30, owner, kGymReadMode) && owner == node.gameObject))
                {
                    transform = candidate;
                    break;
                }
            }
            if (Utils::valid_pointer(transform))
                break;
        }
        if (!Utils::valid_pointer(transform))
        {
            if (node.depth == 0)
                childSearchStatus_ = "Root Transform unresolved";
            continue;
        }

        constexpr std::uint64_t childArrayOffsets[] = { 0x70, 0x78, 0x80 };
        for (const std::uint64_t offset : childArrayOffsets)
        {
            std::uint64_t childArray = 0;
            std::uint64_t childCount = 0;
            if (!mem.TryRead(transform + offset, childArray, kGymReadMode) ||
                !mem.TryRead(transform + offset + 0x10, childCount, kGymReadMode) ||
                !Utils::valid_pointer(childArray) || childCount == 0 || childCount > 24)
                continue;

            std::size_t added = 0;
            for (std::uint64_t index = 0; index < childCount && childSearchNodes_.size() < kMaxChildObjects; ++index)
            {
                std::uint64_t childTransform = 0;
                if (!mem.TryRead(childArray + index * sizeof(std::uint64_t), childTransform, kGymReadMode) ||
                    !Utils::valid_pointer(childTransform))
                    continue;

                constexpr std::uint64_t ownerOffsets[] = { UnityOffsets::Transform_GameObjectOffset, 0x30 };
                for (const std::uint64_t ownerOffset : ownerOffsets)
                {
                    std::uint64_t childObject = 0;
                    std::uint64_t childComponents = 0;
                    std::uint64_t childComponentsCount = 0;
                    if (!mem.TryRead(childTransform + ownerOffset, childObject, kGymReadMode) ||
                        !Utils::valid_pointer(childObject) || childSearchVisited_.contains(childObject) ||
                        !mem.TryRead(childObject + UnityOffsets::GameObject_ComponentsOffset, childComponents, kGymReadMode) ||
                        !mem.TryRead(childObject + UnityOffsets::GameObject_ComponentCountOffset, childComponentsCount, kGymReadMode) ||
                        !Utils::valid_pointer(childComponents) || childComponentsCount == 0 || childComponentsCount > 64)
                        continue;
                    childSearchVisited_.insert(childObject);
                    childSearchNodes_.push_back({ childObject, node.depth + 1 });
                    ++added;
                    break;
                }
            }
            if (added > 0)
                break;
        }
    }

    if (childSearchNodes_.size() > 1)
        childSearchStatus_ = "Checked " + std::to_string(childSearchCursor_ > 0 ? childSearchCursor_ - 1 : 0) +
            "/" + std::to_string(childSearchNodes_.size() - 1) + " child GameObjects";
    else if (childSearchStatus_.empty())
        childSearchStatus_ = "No validated child GameObjects";
    if (childSearchCursor_ >= childSearchNodes_.size())
        childSearchRestart_ = std::chrono::steady_clock::now();
    return 0;
}

void Gym::LearnComponentLinks(const std::uint64_t managedTemplate, GymSnapshot& state)
{
    std::uint64_t native = 0;
    if (!Utils::valid_pointer(managedTemplate) || !mem.TryRead(managedTemplate + UnityOffsets::ManagedObject_NativePointerOffset, native, kGymReadMode) || !Utils::valid_pointer(native))
    {
        componentLinks_.clear();
        componentLinkTemplate_ = 0;
        componentLinkNative_ = 0;
        componentLinkAttempt_ = {};
        componentLinkLog_.clear();
        state.componentLinkStatus = "Template native pointer unavailable";
        return;
    }

    if (componentLinkTemplate_ != managedTemplate || componentLinkNative_ != native)
    {
        componentLinks_.clear();
        componentLinkTemplate_ = managedTemplate;
        componentLinkNative_ = native;
        componentLinkAttempt_ = {};
        componentLinkLog_.clear();
        ResetChildSearch();
    }
    state.templateNative = native;
    const auto now = std::chrono::steady_clock::now();
    if (!componentLinks_.empty() || (componentLinkAttempt_ != std::chrono::steady_clock::time_point{} && now - componentLinkAttempt_ < std::chrono::seconds(5)))
    {
        state.componentLinkStatus = componentLinkStatus_;
        state.componentLinkLog = componentLinkLog_;
        return;
    }
    componentLinkAttempt_ = now;

    std::array<std::uint64_t, 64> words{};
    if (!mem.Read(native, words.data(), sizeof(words), kGymReadMode, "Gym template native layout"))
    {
        componentLinkStatus_ = "Template native block unreadable";
        state.componentLinkStatus = componentLinkStatus_;
        return;
    }
    // Bounded calibration: 0x200 native bytes and 0x80 bytes at each pointer.
    // Equality with the known managed template proves the reference link.
    std::array<std::array<std::uint64_t, 16>, 64> referenced{};
    ScatterReadBatch references(mem, kGymReadMode, "Gym template reference links");
    for (std::size_t index = 0; index < words.size(); ++index)
    {
        if (words[index] == managedTemplate)
            componentLinks_.push_back({ static_cast<std::uint32_t>(index * 8), -1 });
        else if (Utils::valid_pointer(words[index]) && words[index] != native)
            (void)references.Add(words[index], referenced[index]);
    }
    (void)references.Execute();
    for (std::size_t index = 0; index < referenced.size(); ++index)
        for (std::size_t slot = 0; slot < referenced[index].size(); ++slot)
            if (referenced[index][slot] == managedTemplate)
                componentLinks_.push_back({ static_cast<std::uint32_t>(index * 8), static_cast<std::int32_t>(slot * 8) });

    std::ostringstream description;
    if (componentLinks_.empty())
        description << "No matching link in native 0x200 / referenced 0x80 bytes";
    else
    {
        description << componentLinks_.size() << " template-verified links:";
        for (const ComponentLink& link : componentLinks_)
        {
            description << " native+0x" << std::hex << link.first;
            if (link.second >= 0)
                description << " -> +0x" << link.second;
            description << ";";
        }
        ResetChildSearch();
    }
    componentLinkStatus_ = description.str();

    // One bounded dump per template identity, including failed calibration.
    // This preserves the evidence after a short-lived circle disappears.
    if (kWriteDebugFiles && componentLinkLog_.empty())
    {
        try
        {
            const auto folder = std::filesystem::current_path() / "logs";
            std::error_code error;
            std::filesystem::create_directories(folder, error);
            const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
            const auto path = folder / ("gym_component_link_" + std::to_string(stamp) + ".txt");
            std::ofstream log(path);
            if (log)
            {
                log << "Managed template: 0x" << std::hex << managedTemplate << "\nNative template: 0x" << native << "\n" << componentLinkStatus_ << "\n";
                for (std::size_t index = 0; index < words.size(); ++index)
                {
                    log << "native+0x" << index * 8 << " = 0x" << words[index] << '\n';
                    for (std::size_t slot = 0; slot < referenced[index].size(); ++slot)
                        if (referenced[index][slot])
                            log << "  ref+0x" << slot * 8 << " = 0x" << referenced[index][slot] << '\n';
                }
                log.flush();
                if (log.good())
                    componentLinkLog_ = path.string();
            }
        }
        catch (const std::exception&) { /* Diagnostics must not stop the worker. */ }
    }
    state.componentLinkStatus = componentLinkStatus_;
    state.componentLinkLog = componentLinkLog_;
}

std::uint64_t Gym::FindShrinkingCircleBehaviour(const std::vector<std::uint64_t>& gameObjects,
                                                const std::uint64_t shrinkingCircleClass,
                                                std::int32_t& objectsScanned,
                                                const std::uint64_t generation,
                                                std::string* observedClasses) const
{
    objectsScanned = 0;
    if (gameObjects.empty() || !ShouldRead(generation))
        return 0;

    constexpr std::size_t kBatchObjects = 8;
    struct ObjectHeader { std::uint64_t owner{}; std::uint64_t entries{}; std::uint64_t count{}; };
    struct ComponentRead { std::uint64_t address{}; std::uint64_t owner{}; std::uint64_t pointer{}; std::uint64_t owner48{}; std::uint64_t owner30{}; };
    struct LinkRead { std::uint64_t native{}; ComponentLink link{}; std::uint64_t first{}; std::uint64_t managed{}; std::uint64_t klass{}; std::uint64_t backPointer{}; };

    // Legacy candidates remain only when calibration found no link. Every
    // candidate still needs an exact managed->native round trip and GO owner.
    const std::vector<ComponentLink> fallbackLinks{ { 0x18, -1 }, { 0x20, -1 }, { 0x38, -1 }, { 0x18, 0x10 }, { 0x20, 0x10 }, { 0x38, 0x10 } };
    const auto& links = componentLinks_.empty() ? fallbackLinks : componentLinks_;
    for (std::size_t start = 0; start < gameObjects.size() && objectsScanned < kMaxGameObjects && ShouldRead(generation); start += kBatchObjects)
    {
        const std::size_t batchCount = (std::min)(kBatchObjects, gameObjects.size() - start);
        std::vector<ObjectHeader> headers(batchCount);
        ScatterReadBatch headerBatch(mem, kGymReadMode, "Gym QTE object headers");
        for (std::size_t index = 0; index < batchCount; ++index)
        {
            auto& header = headers[index];
            header.owner = gameObjects[start + index];
            if (!Utils::valid_pointer(header.owner))
                continue;
            ++objectsScanned;
            (void)headerBatch.Add(header.owner + UnityOffsets::GameObject_ComponentsOffset, header.entries);
            (void)headerBatch.Add(header.owner + UnityOffsets::GameObject_ComponentCountOffset, header.count);
        }
        (void)headerBatch.Execute();

        std::vector<ComponentRead> components;
        for (const ObjectHeader& header : headers)
        {
            if (!Utils::valid_pointer(header.entries) || header.count == 0 || header.count > 64)
                continue;
            constexpr std::uint64_t layouts[][2] = { { 0x18, 0x10 }, { 0x10, 0x08 } };
            for (const auto& layout : layouts)
                for (std::uint64_t index = 0; index < header.count; ++index)
                    components.push_back({ header.entries + index * layout[0] + layout[1], header.owner });
        }
        if (components.empty())
        {
            if (observedClasses)
                *observedClasses = "component header unavailable";
            continue;
        }
        ScatterReadBatch componentBatch(mem, kGymReadMode, "Gym native components");
        for (auto& component : components)
            (void)componentBatch.Add(component.address, component.pointer);
        (void)componentBatch.Execute();

        ScatterReadBatch owners(mem, kGymReadMode, "Gym component owners");
        for (auto& component : components)
        {
            if (!Utils::valid_pointer(component.pointer))
                continue;
            (void)owners.Add(component.pointer + 0x48, component.owner48);
            (void)owners.Add(component.pointer + 0x30, component.owner30);
        }
        (void)owners.Execute();

        std::unordered_set<std::uint64_t> seenComponents;
        std::vector<LinkRead> reads;
        for (const auto& component : components)
        {
            if (!Utils::valid_pointer(component.pointer) ||
                (component.owner48 != component.owner && component.owner30 != component.owner) ||
                !seenComponents.emplace(component.pointer).second)
                continue;
            for (const auto& link : links)
                reads.push_back({ component.pointer, link });
        }
        ScatterReadBatch firstLinks(mem, kGymReadMode, "Gym component managed links");
        for (auto& read : reads)
            (void)firstLinks.Add(read.native + read.link.first, read.first);
        (void)firstLinks.Execute();

        ScatterReadBatch secondLinks(mem, kGymReadMode, "Gym component indirect links");
        for (auto& read : reads)
        {
            if (read.link.second < 0)
                read.managed = read.first;
            else if (Utils::valid_pointer(read.first))
                (void)secondLinks.Add(read.first + static_cast<std::uint64_t>(read.link.second), read.managed);
        }
        (void)secondLinks.Execute();

        ScatterReadBatch validate(mem, kGymReadMode, "Gym component round trip");
        for (auto& read : reads)
        {
            if (!Utils::valid_pointer(read.managed) || read.managed == componentLinkTemplate_)
                continue;
            (void)validate.Add(read.managed, read.klass);
            (void)validate.Add(read.managed + UnityOffsets::ManagedObject_NativePointerOffset, read.backPointer);
        }
        (void)validate.Execute();

        std::unordered_set<std::uint64_t> seenManaged;
        std::string names;
        for (const auto& read : reads)
        {
            if (read.backPointer != read.native || !Utils::valid_pointer(read.klass) || !seenManaged.emplace(read.managed).second)
                continue;
            if (Utils::valid_pointer(shrinkingCircleClass) && read.klass == shrinkingCircleClass)
                return read.managed;
            if (observedClasses || !Utils::valid_pointer(shrinkingCircleClass))
            {
                const auto name = ReadBehaviourClassName(read.managed);
                if (_stricmp(name.c_str(), "ShrinkingCircleQTE") == 0)
                    return read.managed;
                if (!name.empty() && name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos && names.size() < 160)
                {
                    if (!names.empty())
                        names += ", ";
                    names += name;
                }
            }
        }
        if (observedClasses)
            *observedClasses = std::to_string(seenComponents.size()) + " owned native / " + std::to_string(seenManaged.size()) + " managed" + (names.empty() ? "" : ": " + names);
    }
    return 0;
}

void Gym::ResetCircleTransformCache()
{
    cachedTransformCircle_ = 0;
    cachedManagedTransform_ = 0;
    cachedTransformAccess_ = 0;
    cachedTransformData_ = 0;
    cachedTransformVertices_ = 0;
    cachedTransformIndex_ = -1;
    cachedScaleResolver_.clear();
    lastTransformResolve_ = {};
    lastCircleSignalProbe_ = {};
    cachedOuterCircleScaleValid_ = false;
    cachedOuterCircleScale_ = {};
    outerScaleMotionReference_ = 0.0f;
    lastOuterScaleMotionAt_ = {};
    cachedDynamicImageFillValid_ = false;
    cachedDynamicImageFill_ = 0.0f;
}

bool Gym::ResolveCircleTransform(std::uint64_t circle, std::uint64_t managedTransform,
                                 std::uint64_t dynamicImage, GymSnapshot& state)
{
    if (cachedTransformCircle_ != circle || cachedManagedTransform_ != managedTransform)
        ResetCircleTransformCache();
    cachedManagedTransform_ = managedTransform;

    if (cachedTransformCircle_ == circle && Utils::valid_pointer(cachedTransformAccess_) &&
        Utils::valid_pointer(cachedTransformData_) && Utils::valid_pointer(cachedTransformVertices_) &&
        cachedTransformIndex_ >= 0)
    {
        state.dynamicCircleTransform = cachedTransformAccess_;
        state.transformData = cachedTransformData_;
        state.transformVertices = cachedTransformVertices_;
        state.transformIndex = cachedTransformIndex_;
        state.transformAccessValid = true;
        state.scaleResolver = cachedScaleResolver_;
        return true;
    }

    const auto now = std::chrono::steady_clock::now();
    if (lastTransformResolve_ != std::chrono::steady_clock::time_point{} &&
        now - lastTransformResolve_ < kTransformResolveInterval)
    {
        return false;
    }
    lastTransformResolve_ = now;

    std::uint64_t managedNative = 0;
    if (Utils::valid_pointer(managedTransform))
    {
        (void)mem.TryRead(managedTransform + UnityOffsets::ManagedObject_NativePointerOffset, managedNative, kGymReadMode);
        if (TryCacheTransformAccess(managedNative, circle, "inner border m_CachedPtr", state))
            return true;
        if (TryCacheTransformAccess(managedTransform, circle, "inner border native", state))
            return true;
    }

    if (Utils::valid_pointer(dynamicImage))
    {
        std::uint64_t resolvedTransform = 0;
        if (UnityTransform::TryResolveFromComponent(dynamicImage, resolvedTransform, false) &&
            TryCacheTransformAccess(resolvedTransform, circle, "image GameObject Transform", state))
        {
            return true;
        }
    }

    return false;
}

bool Gym::TryCacheTransformAccess(std::uint64_t candidate, std::uint64_t circle,
                                  const char* resolver, GymSnapshot& state)
{
    if (!Utils::valid_pointer(candidate))
        return false;

    std::uint64_t transformData = 0;
    std::int32_t transformIndex = -1;
    ScatterReadBatch accessRead(mem, kGymReadMode, "Gym transform access");
    if (!accessRead.Add(candidate + UnityOffsets::TransformAccess_HierarchyOffset, transformData) ||
        !accessRead.Add(candidate + UnityOffsets::TransformAccess_IndexOffset, transformIndex) ||
        !accessRead.Execute())
    {
        return false;
    }

    if (transformIndex < 0 || transformIndex >= kMaxTransformIndex)
        return false;

    std::uint64_t vertices = 0;
    const auto resolveHierarchy = [&](std::uint64_t data)
    {
        if (!Utils::valid_pointer(data))
            return false;

        std::uint64_t indices = 0;
        ScatterReadBatch hierarchyRead(mem, kGymReadMode, "Gym transform hierarchy");
        return hierarchyRead.Add(data + UnityOffsets::Hierarchy_VerticesOffset, vertices) &&
               hierarchyRead.Add(data + UnityOffsets::Hierarchy_IndicesOffset, indices) &&
               hierarchyRead.Execute() && Utils::valid_pointer(vertices) && Utils::valid_pointer(indices);
    };

    std::string resolvedBy = resolver ? resolver : "native transform";
    if (!resolveHierarchy(transformData))
    {
        std::uint64_t alternateData = 0;
        (void)mem.TryRead(candidate + 0x90, alternateData, kGymReadMode);
        vertices = 0;
        if (!resolveHierarchy(alternateData))
            return false;

        transformData = alternateData;
        resolvedBy += " +0x90 data";
    }

    cachedTransformCircle_ = circle;
    cachedTransformAccess_ = candidate;
    cachedTransformData_ = transformData;
    cachedTransformVertices_ = vertices;
    cachedTransformIndex_ = transformIndex;
    cachedScaleResolver_ = std::move(resolvedBy);

    state.dynamicCircleTransform = candidate;
    state.transformData = transformData;
    state.transformVertices = vertices;
    state.transformIndex = transformIndex;
    state.transformAccessValid = true;
    state.scaleResolver = cachedScaleResolver_;
    return true;
}

bool Gym::ReadCachedCircleScale(GymVec3& scale) const
{
    scale = {};
    if (!Utils::valid_pointer(cachedTransformVertices_) || cachedTransformIndex_ < 0 ||
        cachedTransformIndex_ >= kMaxTransformIndex)
    {
        return false;
    }

    UnityTransform::TrsX transform{};
    const std::uint64_t address = cachedTransformVertices_ +
        static_cast<std::uint64_t>(cachedTransformIndex_) * sizeof(UnityTransform::TrsX);
    if (!mem.TryRead(address, transform, kGymReadMode))
        return false;

    scale = { transform.s.x, transform.s.y, transform.s.z };
    return true;
}

bool Gym::ProbeCircleScale(const std::uint64_t candidate, const std::uint64_t hierarchyOffset,
                           const std::uint64_t indexOffset, const std::uint64_t verticesOffset,
                           const std::uint64_t indicesOffset, GymVec3& scale) const
{
    scale = {};
    if (!Utils::valid_pointer(candidate))
        return false;

    std::uint64_t hierarchy = 0;
    std::int32_t index = -1;
    ScatterReadBatch accessRead(mem, kGymReadMode, "Gym alternate transform probe");
    if (!accessRead.Add(candidate + hierarchyOffset, hierarchy) ||
        !accessRead.Add(candidate + indexOffset, index) ||
        !accessRead.Execute() || index < 0 || index >= kMaxTransformIndex ||
        !Utils::valid_pointer(hierarchy))
    {
        return false;
    }

    std::uint64_t vertices = 0;
    std::uint64_t indices = 0;
    ScatterReadBatch hierarchyRead(mem, kGymReadMode, "Gym alternate hierarchy probe");
    if (!hierarchyRead.Add(hierarchy + verticesOffset, vertices) ||
        !hierarchyRead.Add(hierarchy + indicesOffset, indices) ||
        !hierarchyRead.Execute() || !Utils::valid_pointer(vertices) || !Utils::valid_pointer(indices))
    {
        return false;
    }

    UnityTransform::TrsX transform{};
    const std::uint64_t address = vertices + static_cast<std::uint64_t>(index) * sizeof(UnityTransform::TrsX);
    if (!mem.TryRead(address, transform, kGymReadMode))
        return false;

    scale = { transform.s.x, transform.s.y, transform.s.z };
    return std::isfinite(scale.x) && std::isfinite(scale.y) && std::isfinite(scale.z) &&
           scale.x > 0.0f && scale.x < 10.0f && scale.y > 0.0f && scale.y < 10.0f &&
           scale.z > 0.0f && scale.z < 10.0f;
}

