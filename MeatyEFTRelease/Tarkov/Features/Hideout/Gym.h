#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

struct GymVec2
{
    float x{};
    float y{};
};

struct GymVec3
{
    float x{};
    float y{};
    float z{};
};

struct GymSnapshot
{
    bool hideoutScanAttempted{};
    bool gameObjectManagerValid{};
    bool objectListValid{};
    bool hideoutAreaValid{};
    bool typeInfoValid{};
    bool overlayClassValid{};
    bool qteControllerClassValid{};
    bool shrinkingCircleClassValid{};
    bool staticFieldsValid{};
    bool controllerValid{};
    bool spawnedListValid{};
    bool shrinkingCircleValid{};
    bool qteCandidateValid{};
    bool circleAnimating{};
    bool workoutActive{};
    bool outerCircleScaleValid{};
    bool dynamicImageFillValid{};
    bool circleResolvedByObjectScan{};
    bool directObjectScanAttempted{};
    bool autoClickEnabled{};
    bool inputDeviceConnected{};
    bool lastAutoClickSucceeded{};
    bool circleScaleValid{};
    bool transformAccessValid{};
    bool predictedSuccess{};
    bool calculatedSuccessWindow{};

    // UI/readiness state. These do not participate in the resolver decisions.
    bool resolverReady{};
    bool readyToStart{};
    bool staticFieldsResolved{};
    bool controllerSpawned{};

    std::uint64_t gameObjectManager{};
    std::uint64_t hideoutArea{};
    std::uint64_t locationScene{};
    std::uint64_t hideoutController{};
    std::uint64_t workoutBehaviour{};
    std::uint64_t typeInfoTable{};
    std::uint64_t overlayClass{};
    std::uint64_t qteControllerClass{};
    std::uint64_t shrinkingCircleClass{};
    std::uint64_t staticFields{};
    std::uint64_t qteController{};
    std::uint64_t spawnedQtes{};
    std::uint64_t shrinkingCircle{};
    std::uint64_t qteCandidate{};
    std::uint64_t templateCircle{};
    std::uint64_t templateNative{};
    std::uint64_t dynamicCircleImage{};
    std::uint64_t dynamicCircleInnerBorder{};
    std::uint64_t dynamicCircleOuterBorder{};
    std::uint64_t dynamicCircleTransform{};
    std::uint64_t transformData{};
    std::uint64_t transformVertices{};

    std::uint64_t staticFieldsOffset{};

    std::int32_t objectCount{};
    std::int32_t directObjectScanCount{};
    std::int32_t spawnedCount{};
    std::int32_t qteTemplateCount{};
    std::int32_t qteTemplateCircleActions{};
    std::int32_t qteDataCount{};
    std::int32_t gymQteDataCount{};
    std::int32_t quickTimeEventCount{};
    std::int32_t targetInput{};
    std::int32_t transformIndex{ -1 };

    float speed{};
    float minScale{};
    float successWindowMinimum{};
    float successWindowMaximum{};
    GymVec2 successRange{};
    GymVec3 circleScale{};
    GymVec3 outerCircleScale{};
    GymVec3 initialDynamicInnerScale{};
    GymVec3 initialDynamicOuterScale{};
    float dynamicImageFill{};

    double successStartScale{};
    double successEndScale{};

    bool isSuccess{};
    bool initialStateCached{};

    std::uint64_t autoClickCount{};
    std::uint64_t updateSerial{};
    double updateMilliseconds{};
    double sampleIntervalMilliseconds{};
    double lastClickSampleAgeMilliseconds{};
    double lastClickDurationMilliseconds{};
    double preparationMs{}, listReadMs{}, componentResolveMs{}, circleFieldsMs{}, scaleReadMs{};
    bool liveComponentCached{};
    bool clickAttempted{};
    std::uint64_t spawnedIdentity{};
    std::string lastCircleTiming;
    std::string circleTimingLog;

    std::string hideoutClassName;
    std::string controllerResolver;
    std::string spawnedCollectionType;
    std::string spawnedCollectionLayout;
    std::string circleResolver;
    std::string scaleResolver;
    std::string spawnedClassNames;
    std::string childSearchStatus;
    std::string qteTemplateStatus;
    std::string componentLinkStatus;
    std::string componentLinkLog;
    std::string qteDataStatus;
    std::string autoClickStatus;
    std::string lastAutoClickEvent;
};

class Gym
{
public:
    Gym() = default;
    ~Gym();

    Gym(const Gym&) = delete;
    Gym& operator=(const Gym&) = delete;

    void Configure(bool enabled, bool autoClick, bool inRaid, bool dmaReady);
    void SetOverviewScanActive(bool active);
    void Stop();

    // Returns true only when a live ShrinkingCircleQTE is found.
    bool Update();

    void Reset();

    [[nodiscard]] bool IsActive() const;
    [[nodiscard]] bool IsWatcherArmed() const { return runtimeActive_.load(std::memory_order_acquire); }
    [[nodiscard]] GymSnapshot GetSnapshot() const;

private:
    static constexpr std::int32_t kMaxSpawnedQtes = 32;
    static constexpr std::int32_t kMaxGameObjects = 100000;

    void WorkerLoop(std::stop_token stopToken);
    void ResetWorkerState();
    void RecordCircleTiming(GymSnapshot& state);
    void PublishSnapshot(GymSnapshot snapshot, std::uint64_t generation);
    [[nodiscard]] bool ShouldRead(std::uint64_t generation) const;

    [[nodiscard]] bool ResolveHideoutArea(GymSnapshot& state, std::uint64_t generation);
    [[nodiscard]] std::uint64_t FindHideoutBehaviour(std::uint64_t gom, std::string& matchedClass, std::uint64_t generation);
    [[nodiscard]] bool ReadGameObjects(std::uint64_t gom, std::vector<std::uint64_t>& gameObjects,
                                       std::uint64_t generation) const;
    [[nodiscard]] std::string ReadBehaviourClassName(std::uint64_t behaviour) const;
    void PublishLastHideoutScan(GymSnapshot& state) const;

    [[nodiscard]] std::uint64_t ResolveTypeInfoTable() const;
    [[nodiscard]] std::uint64_t ResolveClass(std::uint64_t typeInfoTable, std::uint64_t typeIndex, const char* expectedName) const;

    [[nodiscard]] std::uint64_t ResolveOverlayStaticFields(std::uint64_t overlayClass, std::uint64_t qteControllerClass,
                                                           std::uint64_t& resolvedOffset) const;
    [[nodiscard]] std::uint64_t ResolveQteControllerFromHideoutScan(GymSnapshot& state) const;
    [[nodiscard]] std::uint64_t ResolveCircleFromQteTemplates(std::uint64_t controller, std::uint64_t expectedClass,
                                                              GymSnapshot& state) const;
    void ReadQteDataDiagnostics(std::uint64_t controller, GymSnapshot& state) const;

    [[nodiscard]] bool IsObjectOfClass(std::uint64_t object, std::uint64_t expectedClass) const;

    [[nodiscard]] bool ReadSpawnedObjects(std::uint64_t controller, std::uint64_t& collection,
                                          std::vector<std::uint64_t>& objects,
                                          std::string& collectionType,
                                          std::string& collectionLayout) const;

    [[nodiscard]] std::uint64_t FindShrinkingCircle(const std::vector<std::uint64_t>& objects,
                                                    std::uint64_t shrinkingCircleClass,
                                                    std::string& observedClasses, bool& matchedByName,
                                                    bool& matchedGameObjectComponent, bool& matchedChildGameObject,
                                                    std::uint64_t generation);
    [[nodiscard]] std::uint64_t FindShrinkingCircleInChildren(std::uint64_t nativeRoot, std::uint64_t shrinkingCircleClass,
                                                               std::uint64_t generation);
    void ResetChildSearch();
    void LearnComponentLinks(std::uint64_t managedTemplate, GymSnapshot& state);
    [[nodiscard]] std::uint64_t FindShrinkingCircleBehaviour(const std::vector<std::uint64_t>& gameObjects,
                                                             std::uint64_t shrinkingCircleClass,
                                                             std::int32_t& objectsScanned,
                                                             std::uint64_t generation,
                                                             std::string* observedClasses = nullptr) const;
    void ResetCircleTransformCache();
    [[nodiscard]] bool ResolveCircleTransform(std::uint64_t circle, std::uint64_t managedTransform,
                                              std::uint64_t dynamicImage, GymSnapshot& state);
    [[nodiscard]] bool TryCacheTransformAccess(std::uint64_t candidate, std::uint64_t circle,
                                               const char* resolver, GymSnapshot& state);
    [[nodiscard]] bool ReadCachedCircleScale(GymVec3& scale) const;
    [[nodiscard]] bool ProbeCircleScale(std::uint64_t candidate, std::uint64_t hierarchyOffset,
                                        std::uint64_t indexOffset, std::uint64_t verticesOffset,
                                        std::uint64_t indicesOffset, GymVec3& scale) const;

    mutable std::mutex snapshotMutex_;
    GymSnapshot snapshot_{};

    std::mutex workerMutex_;
    std::jthread worker_;
    std::atomic_bool enabled_{ false };
    std::atomic_bool autoClickEnabled_{ false };
    std::atomic_bool inRaid_{ false };
    std::atomic_bool dmaReady_{ false };
    std::atomic_bool runtimeActive_{ false };
    std::atomic_bool overviewScanActive_{ false };
    std::atomic_uint64_t generation_{ 0 };

    std::chrono::steady_clock::time_point lastHideoutScan_{};
    bool lastObjectListValid_{};
    std::int32_t lastObjectCount_{};
    std::uint64_t lastGameObjectManager_{};
    std::uint64_t cachedHideoutArea_{};
    std::uint64_t cachedHideoutRuntimeClass_{};
    std::string cachedHideoutClassName_;

    std::uint64_t lastObservedCircle_{};
    GymSnapshot preparedState_{};
    std::chrono::steady_clock::time_point preparedAt_{};
    std::chrono::steady_clock::time_point lastScaleSampleAt_{};
    double lastClickSampleAgeMilliseconds_{};
    double lastClickDurationMilliseconds_{};
    struct CircleTiming
    {
        std::uint64_t identity{};
        std::uint64_t circle{};
        std::uint64_t serial{};
        std::chrono::steady_clock::time_point started{}, lastSample{};
        double firstResolvedMs{ -1.0 }, maxSampleGapMs{}, maxUpdateMs{};
        double maxPreparationMs{}, maxListReadMs{}, maxComponentResolveMs{}, maxCircleFieldsMs{}, maxScaleReadMs{};
        std::uint32_t polls{}, samples{}, inside{}, attempts{}, dispatches{}, readFailures{}, skippedWindows{};
        float firstScale{}, lastScale{}, lastMin{}, lastMax{};
        float clickScale{}, clickMin{}, clickMax{};
        bool autoClickSeen{}, connectedSeen{}, successFlagSeen{};
    };
    CircleTiming circleTiming_{};
    std::uint64_t circleTimingSerial_{};
    std::vector<std::string> pendingCircleTiming_;
    std::string lastCircleTiming_, circleTimingLog_;
    std::chrono::steady_clock::time_point lastTimingFlush_{};
    struct ComponentLink { std::uint32_t first{}; std::int32_t second{ -1 }; };
    std::vector<ComponentLink> componentLinks_;
    std::uint64_t componentLinkTemplate_{};
    std::uint64_t componentLinkNative_{};
    std::chrono::steady_clock::time_point componentLinkAttempt_{};
    std::string componentLinkStatus_;
    std::string componentLinkLog_;
    std::uint64_t scaleMotionCircle_{};
    float scaleMotionReference_{};
    std::chrono::steady_clock::time_point lastCircleMotionAt_{};
    struct ChildSearchNode { std::uint64_t gameObject{}; std::int32_t depth{}; };
    std::uint64_t childSearchRoot_{};
    std::uint64_t childSearchCircle_{};
    std::uint64_t rootCircle_{};
    std::uint64_t rootCircleNative_{};
    bool rootCircleCacheHit_{};
    bool rootComponentsInspected_{};
    std::string rootComponentClasses_;
    std::vector<ChildSearchNode> childSearchNodes_;
    std::unordered_set<std::uint64_t> childSearchVisited_;
    std::size_t childSearchCursor_{};
    std::chrono::steady_clock::time_point childSearchRestart_{};
    std::string childSearchStatus_;
    std::uint64_t cachedTransformCircle_{};
    std::uint64_t cachedManagedTransform_{};
    std::uint64_t cachedTransformAccess_{};
    std::uint64_t cachedTransformData_{};
    std::uint64_t cachedTransformVertices_{};
    std::int32_t cachedTransformIndex_{ -1 };
    std::string cachedScaleResolver_;
    std::chrono::steady_clock::time_point lastTransformResolve_{};
    std::chrono::steady_clock::time_point lastCircleSignalProbe_{};
    bool cachedOuterCircleScaleValid_{};
    GymVec3 cachedOuterCircleScale_{};
    float outerScaleMotionReference_{};
    std::chrono::steady_clock::time_point lastOuterScaleMotionAt_{};
    bool cachedDynamicImageFillValid_{};
    float cachedDynamicImageFill_{};
    std::uint64_t autoClickCount_{};
    std::uint64_t updateSerial_{};
    std::chrono::steady_clock::time_point lastDirectQteScan_{};
    std::int32_t lastDirectQteObjectCount_{};
    std::uint64_t lastPublishedSpawnedQtes_{};
    std::chrono::steady_clock::time_point qteDataDiagnosticsAt_{};
    std::uint64_t qteDataDiagnosticsController_{};
    std::int32_t qteDataDiagnosticsCount_{};
    std::int32_t gymQteDataDiagnosticsCount_{};
    std::int32_t quickTimeEventDiagnosticsCount_{};
    std::string qteDataDiagnosticsStatus_;
    bool lastPredictedSuccess_{};
    bool lastAutoClickSucceeded_{};
    std::string lastAutoClickEvent_;
};

extern Gym GYM;

