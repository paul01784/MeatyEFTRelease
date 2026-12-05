#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <optional>
#include <chrono>
#include <random>
#include <unordered_map>
#include <glm/glm.hpp>
#include "Ballistics.h"
#include "../../Unity/cameraManager.h"
#include "../../GameWorld/RegisteredPlayers.h"
#include "../../../UI/render.h"

struct TargetResult
{
    Player player{};

    boneListIndexes selectedBone = boneListIndexes::Head;

    glm::vec3 boneWorldPos{};
    glm::vec2 screenPos{};

    float worldDistanceSq = FLT_MAX;
    float screenDistanceSq = FLT_MAX;
};

struct AimReferencePoint
{
    glm::vec2 pos{};
    bool valid = false;
    std::uint64_t cameraVersion = 0;
    std::uint64_t fireportVersion = 0;
};

struct AimPredictionContext
{
    bool enabled = false;
    glm::vec3 sourcePosition{};
    BallisticsInfo ballistics{};
};

class ReadOnlyAim
{
public:
    void aimTask();

    bool moveToTargetBone(const TargetResult& target, const glm::vec2& aimRef);

    std::optional<TargetResult> getLiveTarget() const;
    std::optional<TargetResult> getActiveTarget() const;

    AimReferencePoint resolveAimReference() const;
    AimReferencePoint resolveAimReference(const CameraManagerState& camera) const;

private:
    std::optional<TargetResult> buildTargetResult(const Player& entity, float maxDistance, float fovRadiusPx,
                                                  const glm::vec2& aimRef,
                                                  const CameraManagerState& camera,
                                                  const PlayerLocalState& localState,
                                                  const AimPredictionContext& prediction,
                                                  bool useClosestBoneToFireport,
                                                  bool enforceFov = true) const;

    bool getSelectedBonePosition(const Player& entity, boneListIndexes selectedBone, glm::vec3& outPosition) const;

    bool getClosestBoneToAimReference(const Player& entity, const glm::vec2& aimRef,
                                      const CameraManagerState& camera,
                                      boneListIndexes& outBone, glm::vec3& outPosition) const;

    bool getWeightedBoneToAimReference(const Player& entity, const glm::vec2& aimRef,
                                       const CameraManagerState& camera,
                                       boneListIndexes& outBone, glm::vec3& outPosition) const;

    std::optional<TargetResult> findBestTarget(const std::vector<Player>& snapshot, TargetMode mode,
                                               float maxDistance, float fovRadiusPx, const glm::vec2& aimRef,
                                               const CameraManagerState& camera,
                                               const PlayerLocalState& localState,
                                               const AimPredictionContext& prediction,
                                               bool useClosestBoneToFireport) const;

    std::optional<TargetResult> refreshTargetByInstance(const std::vector<Player>& snapshot, uint64_t instance,
                                                        float maxDistance, float fovRadiusPx,
                                                        const glm::vec2& aimRef,
                                                        const CameraManagerState& camera,
                                                        const PlayerLocalState& localState,
                                                        const AimPredictionContext& prediction,
                                                        bool useClosestBoneToFireport) const;

    void clearTargetState(bool keyIsHeld);
    void pauseTargetState(bool keyIsHeld);
    void resetMovementState();

private:
    mutable std::shared_mutex m_targetMutex;

    std::optional<TargetResult> m_liveTarget;
    std::optional<TargetResult> m_activeTarget;
    std::uint64_t m_lockedInstance = 0;

    bool m_wasKeyHeld = false;
    mutable std::unordered_map<std::uint64_t, int> m_weightedZoneByInstance;
    mutable std::mt19937 m_weightedZoneRandom{ std::random_device{}() };
    glm::vec2 m_moveRemainder{};
    std::chrono::steady_clock::time_point m_lastMoveTime{};
    std::uint64_t m_lastMoveCameraVersion = 0;
    std::uint64_t m_lastMoveFireportVersion = 0;
    std::uint64_t m_moveInstance = 0;
    boneListIndexes m_moveBone = boneListIndexes::Head;
    glm::vec2 m_previousError{};
    bool m_aimSettled = false;

};

extern ReadOnlyAim readOnlyAim;
