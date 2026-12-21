#include "ReadOnlyAim.h"
#include "../../Unity/cameraManager.h"
#include "FireportTracker.h"
#include "../../../UI/globals.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include "../../../Core/InputDevice.h"

ReadOnlyAim readOnlyAim;

std::uint64_t GetActiveAimTargetInstance()
{
    if (!aimGlobals::aimEnabled || !aimGlobals::highlightTargetedPlayer)
        return 0;

    const std::optional<TargetResult> target = readOnlyAim.getActiveTarget();
    return target.has_value() ? target->player.instance : 0;
}

namespace
{
    enum AimBoneZone : std::size_t { HeadZone, CenterZone, LowerZone };

    constexpr std::array<boneListIndexes, 12> kAimBones =
    {
        boneListIndexes::Pelvis,
        boneListIndexes::Head,
        boneListIndexes::Neck,
        boneListIndexes::Spine,
        boneListIndexes::LForearm,
        boneListIndexes::LPalm,
        boneListIndexes::RForearm,
        boneListIndexes::RPalm,
        boneListIndexes::LThigh,
        boneListIndexes::LFoot,
        boneListIndexes::RThigh,
        boneListIndexes::RFoot
    };

    AimBoneZone ZoneForBone(boneListIndexes bone)
    {
        switch (bone)
        {
        case boneListIndexes::Head:
        case boneListIndexes::Neck:
            return HeadZone;
        case boneListIndexes::LThigh:
        case boneListIndexes::LFoot:
        case boneListIndexes::RThigh:
        case boneListIndexes::RFoot:
            return LowerZone;
        default:
            return CenterZone;
        }
    }

}

AimReferencePoint ReadOnlyAim::resolveAimReference() const
{
    const CameraManagerSnapshot cameraSnapshot = cameraManagerTest.snapshot();
    if (!cameraSnapshot || !cameraSnapshot->valid)
        return {};

    return resolveAimReference(*cameraSnapshot);
}

AimReferencePoint ReadOnlyAim::resolveAimReference(const CameraManagerState& camera) const
{
    const FireportPose pose = g_fireport.snapshot();
    if (!IsFireportPoseFresh(pose, kFireportAimMaxAge))
        return {};

    const glm::vec3 endpoint =
        pose.worldOrigin +
        pose.worldForward * kFireportProjectionDistanceM;
    glm::vec2 screen{};
    if (!CameraManager::worldToScreen(
        camera,
        endpoint,
        screen,
        espGlobals::gameRes.x,
        espGlobals::gameRes.y))
    {
        return {};
    }

    if (screen.x < 0.0f ||
        screen.x > espGlobals::gameRes.x ||
        screen.y < 0.0f ||
        screen.y > espGlobals::gameRes.y)
    {
        return {};
    }

    return {screen, true, camera.version, pose.version};
}

std::optional<TargetResult> ReadOnlyAim::buildTargetResult(const Player& entity, float maxDistance, float fovRadiusPx, const glm::vec2& aimRef, const CameraManagerState& camera, const PlayerLocalState& localState, const AimPredictionContext& prediction, bool useClosestBoneToFireport, bool enforceFov) const
{
    if (!Utils::valid_pointer(entity.instance) ||
        entity.instance == localState.instance ||
        entity.isLocal ||
        entity.isBTR ||
        entity.isInBTR ||
        entity.isFriend ||
        entity.isDead ||
        entity.hasExfiled)
    {
        return std::nullopt;
    }

    if (!localState.groupId.empty() && entity.groupId == localState.groupId)
        return std::nullopt;

    const glm::vec3 worldDelta = entity.location - localState.location;

    const float worldDistanceSq = glm::dot(worldDelta, worldDelta);
    const float maxDistanceSq = maxDistance * maxDistance;

    if (!std::isfinite(worldDistanceSq) || worldDistanceSq > maxDistanceSq)
        return std::nullopt;

    boneListIndexes selectedBone = entity.isAi ? aimGlobals::aiBone : aimGlobals::pmcBone;
    glm::vec3 selectedBoneWorldPos{};
    const bool ignoreClosestBone = entity.isAi
        ? aimGlobals::aiIgnoreClosestBone
        : aimGlobals::pmcIgnoreClosestBone;
    const bool useWeightedZones = aimGlobals::aimWeightedBoneZones && !useClosestBoneToFireport;
    const bool foundSelectedBone = useWeightedZones
        ? getWeightedBoneToAimReference(entity, aimRef, camera, selectedBone, selectedBoneWorldPos)
        : useClosestBoneToFireport && !ignoreClosestBone
            ? getClosestBoneToAimReference(entity, aimRef, camera, selectedBone, selectedBoneWorldPos)
            : getSelectedBonePosition(entity, selectedBone, selectedBoneWorldPos);

    if (!foundSelectedBone)
        return std::nullopt;

    if (prediction.enabled)
    {
        const auto now = std::chrono::steady_clock::now();
        const bool freshVelocity = entity.worldVelocityValid && entity.lastWorldVelocityUpdate != std::chrono::steady_clock::time_point{} &&
            now >= entity.lastWorldVelocityUpdate && now - entity.lastWorldVelocityUpdate <= std::chrono::milliseconds(250);
        if (!freshVelocity)
            return std::nullopt;

        const BallisticSimulationResult simulation = BallisticsCalculator::Simulate(prediction.sourcePosition, selectedBoneWorldPos, prediction.ballistics);
        if (!simulation.valid)
            return std::nullopt;

        selectedBoneWorldPos += entity.worldVelocity * simulation.travelTime;
        selectedBoneWorldPos.y += simulation.dropCompensation;
    }

    glm::vec2 selectedBoneScreenPos{};
    if (!CameraManager::worldToScreen(camera, selectedBoneWorldPos, selectedBoneScreenPos, espGlobals::gameRes.x, espGlobals::gameRes.y))
        return std::nullopt;

    if (!std::isfinite(selectedBoneScreenPos.x) || !std::isfinite(selectedBoneScreenPos.y))
        return std::nullopt;

    const glm::vec2 adjustedScreenPos = selectedBoneScreenPos;
    const glm::vec2 screenDelta = adjustedScreenPos - aimRef;
    const float screenDistanceSq = glm::dot(screenDelta, screenDelta);
    const float fovRadiusSq = fovRadiusPx * fovRadiusPx;

    if (!std::isfinite(screenDistanceSq) || (enforceFov && screenDistanceSq > fovRadiusSq))
        return std::nullopt;

    TargetResult result{};
    result.player = entity;
    result.selectedBone = selectedBone;
    result.boneWorldPos = selectedBoneWorldPos;
    result.screenPos = adjustedScreenPos;
    result.worldDistanceSq = worldDistanceSq;
    result.screenDistanceSq = screenDistanceSq;
    return result;
}

bool ReadOnlyAim::getSelectedBonePosition(const Player& entity, boneListIndexes selectedBone, glm::vec3& outPosition) const
{
    const size_t boneIndex = static_cast<size_t>(selectedBone);

    if (boneIndex >= entity.bonePositions.size() ||
        boneIndex >= entity.bonePtrs.size() ||
        !Utils::valid_pointer(entity.bonePtrs[boneIndex]))
    {
        return false;
    }

    const glm::vec3& position = entity.bonePositions[boneIndex];

    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
        return false;

    if (position == glm::vec3{})
        return false;

    outPosition = position;
    return true;
}

bool ReadOnlyAim::getClosestBoneToAimReference(const Player& entity, const glm::vec2& aimRef, const CameraManagerState& camera, boneListIndexes& outBone, glm::vec3& outPosition) const
{
    bool foundBone = false;
    float closestDistanceSq = std::numeric_limits<float>::max();

    for (const boneListIndexes bone : kAimBones)
    {
        glm::vec3 bonePosition{};
        if (!getSelectedBonePosition(entity, bone, bonePosition))
            continue;

        glm::vec2 boneScreenPosition{};
        if (!CameraManager::worldToScreen(camera, bonePosition, boneScreenPosition, espGlobals::gameRes.x, espGlobals::gameRes.y))
            continue;

        const glm::vec2 delta = boneScreenPosition - aimRef;
        const float distanceSq = glm::dot(delta, delta);

        if (!std::isfinite(distanceSq) || distanceSq >= closestDistanceSq)
            continue;

        closestDistanceSq = distanceSq;
        outBone = bone;
        outPosition = bonePosition;
        foundBone = true;
    }

    return foundBone;
}

bool ReadOnlyAim::getWeightedBoneToAimReference(const Player& entity, const glm::vec2& aimRef, const CameraManagerState& camera, boneListIndexes& outBone, glm::vec3& outPosition) const
{
    std::array<int, 3> weights = {
        (std::clamp)(aimGlobals::headZonePercent, 0, 100),
        (std::clamp)(aimGlobals::centerZonePercent, 0, 100),
        (std::clamp)(aimGlobals::lowerZonePercent, 0, 100)
    };
    int totalWeight = weights[HeadZone] + weights[CenterZone] + weights[LowerZone];
    if (totalWeight == 0)
    {
        weights = { 1, 1, 1 };
        totalWeight = 3;
    }

    AimBoneZone selectedZone = HeadZone;
    const auto cachedZone = m_weightedZoneByInstance.find(entity.instance);
    if (cachedZone != m_weightedZoneByInstance.end())
        selectedZone = static_cast<AimBoneZone>(cachedZone->second);
    else
    {
        std::uniform_int_distribution<int> distribution(0, totalWeight - 1);
        int selection = distribution(m_weightedZoneRandom);
        for (std::size_t zone = 0; zone < weights.size(); ++zone)
        {
            if (selection < weights[zone])
            {
                selectedZone = static_cast<AimBoneZone>(zone);
                break;
            }
            selection -= weights[zone];
        }
        m_weightedZoneByInstance[entity.instance] = static_cast<int>(selectedZone);
    }

    bool foundBone = false;
    float closestDistanceSq = std::numeric_limits<float>::max();
    for (const boneListIndexes bone : kAimBones)
    {
        if (ZoneForBone(bone) != selectedZone)
            continue;

        glm::vec3 bonePosition{};
        if (!getSelectedBonePosition(entity, bone, bonePosition))
            continue;

        glm::vec2 boneScreenPosition{};
        if (!CameraManager::worldToScreen(camera, bonePosition, boneScreenPosition, espGlobals::gameRes.x, espGlobals::gameRes.y))
            continue;

        const glm::vec2 delta = boneScreenPosition - aimRef;
        const float distanceSq = glm::dot(delta, delta);
        if (!std::isfinite(distanceSq) || distanceSq >= closestDistanceSq)
            continue;

        closestDistanceSq = distanceSq;
        outBone = bone;
        outPosition = bonePosition;
        foundBone = true;
    }

    return foundBone || getClosestBoneToAimReference(entity, aimRef, camera, outBone, outPosition);
}

std::optional<TargetResult> ReadOnlyAim::findBestTarget(const std::vector<Player>& snapshot, TargetMode mode, float maxDistance, float fovRadiusPx, const glm::vec2& aimRef, const CameraManagerState& camera, const PlayerLocalState& localState, const AimPredictionContext& prediction, bool useClosestBoneToFireport) const
{
    std::optional<TargetResult> bestTarget;

    for (const Player& entity : snapshot) {
        const auto candidate = buildTargetResult(
            entity,
            maxDistance,
            fovRadiusPx,
            aimRef,
            camera,
            localState,
            prediction,
            useClosestBoneToFireport);
        if (!candidate.has_value())
            continue;

        if (!bestTarget.has_value()) {
            bestTarget = candidate;
            continue;
        }

        bool replace = false;
        switch (mode) {
        case TargetMode::FOV:
            replace = candidate->screenDistanceSq < bestTarget->screenDistanceSq;
            break;
        case TargetMode::CQB: {
            constexpr float distanceTieThresholdSq = 0.01f;
            if (candidate->worldDistanceSq < bestTarget->worldDistanceSq)
                replace = true;
            else if (std::fabs(candidate->worldDistanceSq - bestTarget->worldDistanceSq) < distanceTieThresholdSq)
                replace = candidate->screenDistanceSq < bestTarget->screenDistanceSq;
            break;
        }
        default:
            break;
        }

        if (replace)
            bestTarget = candidate;
    }

    return bestTarget;
}

std::optional<TargetResult> ReadOnlyAim::refreshTargetByInstance(const std::vector<Player>& snapshot,uint64_t instance, float maxDistance, float fovRadiusPx, const glm::vec2& aimRef, const CameraManagerState& camera, const PlayerLocalState& localState, const AimPredictionContext& prediction, bool useClosestBoneToFireport) const
{
    if (!instance)
        return std::nullopt;

    for (const Player& entity : snapshot) {
        if (entity.instance != instance)
            continue;
        return buildTargetResult(
            entity,
            maxDistance,
            fovRadiusPx,
            aimRef,
            camera,
            localState,
            prediction,
            useClosestBoneToFireport,
            false);
    }

    return std::nullopt;
}

void ReadOnlyAim::resetMovementState()
{
    m_moveRemainder = {};
    m_lastMoveTime = {};
    m_lastMoveCameraVersion = 0;
    m_lastMoveFireportVersion = 0;
    m_moveInstance = 0;
    m_moveBone = boneListIndexes::Head;
    m_previousError = {};
    m_aimSettled = false;
}

void ReadOnlyAim::clearTargetState(bool keyIsHeld)
{
    std::unique_lock lock(m_targetMutex);
    m_weightedZoneByInstance.clear();
    m_liveTarget.reset();
    m_activeTarget.reset();
    m_lockedInstance = 0;
    m_wasKeyHeld = keyIsHeld;
    resetMovementState();
}

void ReadOnlyAim::pauseTargetState(bool keyIsHeld)
{
    if (!keyIsHeld)
    {
        clearTargetState(false);
        return;
    }

    std::unique_lock lock(m_targetMutex);
    m_liveTarget.reset();
    m_wasKeyHeld = true;
    resetMovementState();
}

void ReadOnlyAim::aimTask()
{
    if (!inputDevice.IsConnected())
    {
        clearTargetState(false);
        return;
    }

    if (!mem.IsDmaOperational())
    {
        clearTargetState(false);
        return;
    }

    if (!aimGlobals::aimEnabled)
    {
        clearTargetState(false);
        return;
    }

    auto* keyboard = mem.GetKeyboard();
    if (!keyboard)
    {
        clearTargetState(false);
        return;
    }

    const bool keyIsHeld = keyboard->IsKeyDown(static_cast<int>(keyGlobals::aimKey));
    bool wasKeyHeld = false;
    {
        std::shared_lock lock(m_targetMutex);
        wasKeyHeld = m_wasKeyHeld;
    }
    if (keyIsHeld != wasKeyHeld)
        m_weightedZoneByInstance.clear();

    const CameraManagerSnapshot cameraSnapshot = cameraManagerTest.snapshot();
    if (!cameraSnapshot || !cameraSnapshot->valid) {
        pauseTargetState(keyIsHeld);
        return;
    }

    const AimReferencePoint aimRefPoint = resolveAimReference(*cameraSnapshot);
    if (!aimRefPoint.valid)
    {
        pauseTargetState(keyIsHeld);
        return;
    }

    const glm::vec2 aimRef = aimRefPoint.pos;

    const PlayerSnapshot snapshotHandle = registeredPlayers.getCacheSnapshot();
    const PlayerLocalStateSnapshot localState = registeredPlayers.getLocalStateSnapshot();
    const PlayerCollection& snapshot = *snapshotHandle;
    if (snapshot.empty()) {
        pauseTargetState(keyIsHeld);
        return;
    }

    const float maxDistance = std::clamp(static_cast<float>(aimGlobals::aimDistance), 1.0f, 2000.0f);
    const float fovRadius = std::isfinite(aimGlobals::aimFOV)
        ? std::clamp(aimGlobals::aimFOV, 1.0f, 200.0f)
        : 1.0f;
    const bool targetLockEnabled = aimGlobals::targetLock;
    const bool useClosestBoneToFireport = aimGlobals::aimClosestBoneToFireport;

    AimPredictionContext prediction{};

    if (aimGlobals::predictionEnabled)
    {
        const auto localPlayer = std::find_if(
            snapshot.begin(),
            snapshot.end(),
            [](const Player& player)
            {
                return player.isLocal;
            });

        if (localPlayer != snapshot.end() &&
            localPlayer->observedHandsInfo.ballistics.IsValid())
        {
            const FireportPose fireport = g_fireport.snapshot();

            prediction.enabled = true;
            prediction.sourcePosition = IsFireportPoseFresh(
                fireport,
                kFireportAimMaxAge)
                ? fireport.worldOrigin
                : localState->location;
            prediction.ballistics = localPlayer->observedHandsInfo.ballistics;
        }
    }

    if (aimGlobals::predictionEnabled && !prediction.enabled)
    {
        pauseTargetState(keyIsHeld);
        return;
    }

    const auto liveTarget = findBestTarget(
        snapshot,
        aimGlobals::targetMode,
        maxDistance,
        fovRadius,
        aimRef,
        *cameraSnapshot,
        *localState,
        prediction,
        useClosestBoneToFireport);

    std::uint64_t lockedInstance = 0;
    {
        std::shared_lock lock(m_targetMutex);
        lockedInstance = m_lockedInstance;
    }

    const bool keyJustPressed = keyIsHeld && !wasKeyHeld;
    std::optional<TargetResult> newActiveTarget;

    if (!keyIsHeld) {
        newActiveTarget.reset();
        lockedInstance = 0;
    } else if (!targetLockEnabled) {
        newActiveTarget = liveTarget;
        lockedInstance = 0;
    } else {
        if (keyJustPressed)
            lockedInstance = liveTarget ? liveTarget->player.instance : 0;
        else if (lockedInstance == 0 && liveTarget)
            lockedInstance = liveTarget->player.instance;

        if (lockedInstance != 0)
        {
            newActiveTarget = liveTarget;
            if (!newActiveTarget || newActiveTarget->player.instance != lockedInstance)
            {
                newActiveTarget = refreshTargetByInstance(
                        snapshot,
                        lockedInstance,
                        maxDistance,
                        fovRadius,
                        aimRef,
                        *cameraSnapshot,
                        *localState,
                        prediction,
                        useClosestBoneToFireport);
            }
        }
    }

    std::optional<TargetResult> targetToMove;
    {
        std::unique_lock lock(m_targetMutex);
        m_liveTarget = liveTarget;
        m_activeTarget = newActiveTarget;
        m_lockedInstance = lockedInstance;
        m_wasKeyHeld = keyIsHeld;
        targetToMove = m_activeTarget;
    }

    if (keyIsHeld && targetToMove.has_value())
    {
        if (m_moveInstance != targetToMove->player.instance || m_moveBone != targetToMove->selectedBone)
        {
            resetMovementState();
            m_moveInstance = targetToMove->player.instance;
            m_moveBone = targetToMove->selectedBone;
        }

        if (aimRefPoint.cameraVersion == m_lastMoveCameraVersion || aimRefPoint.fireportVersion == m_lastMoveFireportVersion)
            return;

        m_lastMoveCameraVersion = aimRefPoint.cameraVersion;
        m_lastMoveFireportVersion = aimRefPoint.fireportVersion;
        moveToTargetBone(*targetToMove, aimRef);
    }
    else
    {
        resetMovementState();
    }
}

bool ReadOnlyAim::moveToTargetBone(const TargetResult& target, const glm::vec2& aimRef)
{
    if (!aimGlobals::aimEnabled || !inputDevice.IsConnected())
    {
        resetMovementState();
        return false;
    }

    const float errorX = target.screenPos.x - aimRef.x;
    const float errorY = target.screenPos.y - aimRef.y;

    if (!std::isfinite(errorX) || !std::isfinite(errorY))
        return false;

    const float errorDistanceSq = (errorX * errorX) + (errorY * errorY);
    if (!std::isfinite(errorDistanceSq))
        return false;

    const float deadZonePixels = std::isfinite(aimGlobals::aimDeadzonePixels)
        ? std::clamp(aimGlobals::aimDeadzonePixels, 0.1f, 1000.0f)
        : 1.0f;
    const auto now = std::chrono::steady_clock::now();
    float deltaSeconds = 0.01f;
    if (m_lastMoveTime != std::chrono::steady_clock::time_point{})
    {
        deltaSeconds = std::chrono::duration<float>(now - m_lastMoveTime).count();
        if (!std::isfinite(deltaSeconds))
            deltaSeconds = 0.01f;
    }
    m_lastMoveTime = now;
    deltaSeconds = std::clamp(deltaSeconds, 0.001f, 0.025f);

    const float resumeRadius = deadZonePixels + std::max(0.5f, deadZonePixels * 0.25f);
    const float stopRadius = m_aimSettled ? resumeRadius : deadZonePixels;
    if (errorDistanceSq <= stopRadius * stopRadius)
    {
        m_aimSettled = true;
        m_moveRemainder = {};
        m_previousError = {};
        return false;
    }
    m_aimSettled = false;

    if (errorX * m_previousError.x <= 0.0f)
        m_moveRemainder.x = 0.0f;
    if (errorY * m_previousError.y <= 0.0f)
        m_moveRemainder.y = 0.0f;
    m_previousError = {errorX, errorY};

    const float smooth = std::isfinite(aimGlobals::aimSmooth)
        ? std::clamp(aimGlobals::aimSmooth, 1.0f, 1000.0f)
        : 1.0f;
    const float speedPixelsPerSecond = std::isfinite(aimGlobals::aimSpeedPixelsPerSecond)
        ? std::clamp(aimGlobals::aimSpeedPixelsPerSecond, 1.0f, 10000.0f)
        : 1200.0f;

    const float errorDistance = std::sqrt(errorDistanceSq);
    const float responseAlpha = smooth <= 1.0f ? 1.0f : -std::expm1(std::log1p(-1.0f / smooth) * (deltaSeconds / 0.01f));
    const float responseDistance = (errorDistance - deadZonePixels) * responseAlpha;
    const float maxStepPixels = speedPixelsPerSecond * deltaSeconds;
    const float stepDistance = std::min(responseDistance, maxStepPixels);

    if (!std::isfinite(stepDistance) || stepDistance <= 0.0f)
        return false;

    const glm::vec2 screenMove = glm::vec2(errorX, errorY) * (stepDistance / errorDistance);
    const float deviceCalibrationX = inputDevice.GetMouseUnitsPerScreenPixelX();
    const float deviceCalibrationY = inputDevice.GetMouseUnitsPerScreenPixelY();
    const float calibrationX = std::isfinite(deviceCalibrationX)
        ? std::max(0.001f, deviceCalibrationX)
        : 1.0f;
    const float calibrationY = std::isfinite(deviceCalibrationY)
        ? std::max(0.001f, deviceCalibrationY)
        : 1.0f;

    glm::vec2 hardwareMove = {
        screenMove.x * calibrationX + m_moveRemainder.x,
        screenMove.y * calibrationY + m_moveRemainder.y
    };

    constexpr float maxMovePerCommand = 127.0f;
    hardwareMove.x = std::clamp(hardwareMove.x, -maxMovePerCommand, maxMovePerCommand);
    hardwareMove.y = std::clamp(hardwareMove.y, -maxMovePerCommand, maxMovePerCommand);

    const int dx = static_cast<int>(std::lround(hardwareMove.x));
    const int dy = static_cast<int>(std::lround(hardwareMove.y));
    const glm::vec2 nextRemainder = hardwareMove - glm::vec2(dx, dy);

    if (dx == 0 && dy == 0)
    {
        m_moveRemainder = nextRemainder;
        return false;
    }

    if (!inputDevice.Move(dx, dy, 25))
    {
        return false;
    }

    m_moveRemainder = nextRemainder;
    return true;
}

std::optional<TargetResult> ReadOnlyAim::getLiveTarget() const
{
    std::shared_lock lock(m_targetMutex);
    return m_liveTarget;
}

std::optional<TargetResult> ReadOnlyAim::getActiveTarget() const
{
    std::shared_lock lock(m_targetMutex);
    return m_activeTarget;
}
