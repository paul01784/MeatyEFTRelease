#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

#include "render.h"
#include "../Core/KeyManager/KeyManager.h"
#include "../external/glm/glm.hpp"

class Player;
struct LootEntity;

struct WidgetWindowSettings {
    bool fixedPosition = true;
    bool useAppOpacity = true;
    float detachedX = 10.0f;
    float detachedY = 56.0f;
    bool hasDetachedPosition = false;

    // Runtime-only state. These values are deliberately not serialized.
    bool restoreDetachedPosition = true;
    bool positionSavePending = false;
};

struct globals {
    static std::string appVersion;
    static std::string latestAppVersion;
    static bool showVersionMismatchWarning;
    static float appTextScale;
    static float appWindowAlpha;
    static float appRadarMaxFPS;
    static bool appMaximizeWindow;
    static bool appHideTitlebar;
    static bool useMeatyJsonMirror;
    static std::string dogTagAPIKey;

    static WidgetWindowSettings lootWidgetWindow;
    static WidgetWindowSettings exfilWidgetWindow;
    static WidgetWindowSettings topLootWidgetWindow;
    static WidgetWindowSettings playersWidgetWindow;
    static WidgetWindowSettings settingsWindow;
    static WidgetWindowSettings fuserSettingsWindow;
    static WidgetWindowSettings inputDeviceWindow;
    static WidgetWindowSettings lootFiltersWindow;
    static WidgetWindowSettings questsWindow;
    static WidgetWindowSettings watchListWindow;
    static WidgetWindowSettings debugWindow;

    static std::string radarSubText;

    static double taskPlayers;
    static double taskPlayerPositions;
    static double taskPlayersBones;
    static double taskStaticVisibility;
    static double taskGrenades;
    static double taskPlayersEquipment;
    static double taskPlayerMetadata;
    static double taskExfil;
    static double taskLoot;
    static double taskCorpseLootRefresh;
    static double taskQuest;
    static double taskWishManager;
    static double taskTripWire;
    static double taskKeyManager;
    static double taskCamera;
    static double taskFireport;
    static double taskMemoryManager;
    static double taskRaidMonitor;
    static double taskAim;

};

struct appMenu {

    static bool appSettings;
    static bool appFuser;
    static bool appInputDevice;
    static bool appLootFilters;
    static bool appQuests;
    static bool appWatchList;

    static bool widgetPlayers;
    static bool widgetTopLoot;
    static bool widgetExfil;
    static bool widgetExfil_Scav;
    static bool widgetLoot;
    static bool widgetDebug;
};



enum class MapFollowMode : std::uint8_t
{
    Free,
    Local,
    Player
};

struct mapGlobals {
    static std::atomic<MapFollowMode> followMode;
    static std::atomic_uint64_t followPlayerInstance;
    static glm::vec3 lootFocusRippleLocation;
    static std::chrono::steady_clock::time_point lootFocusRippleUntil;

    static glm::vec3 getFocusPoint();
    static void setFocusPoint(const glm::vec3& point);
    static void clearFocusPoint();
    static bool isFollowing();
    static bool isFollowingLocal();
    static bool isFollowingPlayer(std::uint64_t instance);
    static void setFree();
    static void setFollowLocal();
    static void setFollowPlayer(std::uint64_t instance);
    static void toggleFollowLocal();
    static void startLootFocusRipple(const glm::vec3& location);

private:
    static glm::vec3 focusPoint;
    static std::mutex focusPointMutex;
};


struct gameGlobals {
    static bool gameRunning;
    static bool inHideout;
};

struct hideoutGlobals {
    static bool gymEnabled;
    static bool gymAutoClick;
    static bool neededLootFilterEnabled;
    static glm::vec4 neededLootFilterColour;
};

struct appGlobals {
    static std::atomic_bool runRadar;
    static std::atomic_bool runThreads;
};

struct memoryGlobals {
    static std::atomic_bool dmaConnected;
    static std::atomic_bool processFound;
    static bool dmaAutoConnect;
    static bool dmaCloseAll;
    static bool dmaShowStats;
    static int lootInitSpeed;
    static int lootUpdateSpeed;

    static void applyLootUpdateSpeed();
    [[nodiscard]] static std::chrono::milliseconds getLootUpdateInterval();
};

struct radarGlobals {
    static bool minimalView;
    static bool drawLoot;
    static bool drawQuestHelper;
    static bool drawGrenades;
    static bool drawTripwires;
    static bool drawTripwireLine;
    static bool drawExfils;
    static bool drawSecretExfils;
    static bool drawTransitExfils;
    static int localAimLine;
    static int friendAimLine;
    static int enemyAimLine;
    static bool drawAimLineTargets;
    static float aimLineTargetAngle;
    static int aimLineTargetMaxDistance;
    static bool getPlayerEquip;
    static bool drawPlayerEquip;
    static bool drawHandItem;
    static bool getPlayerStats;
    // 0 = persistent PvP, 1 = PvP Seasonal.
    static int tarkovDevDataMode;
    static float textScale;
    static float markerScale;
    static int fontIndex;
    static bool fontBold;

};

struct espGlobals {
    static bool espEnabled;
    static int drawPmcDist;
    static int drawPScavDist;
    static int drawScavDist;
    static int drawBossDist;
    static int drawUsecDist;
    static bool fuserDistanceFadeEnabled;
    static int fuserFadeStartDistance;
    static int fuserFadeEndDistance;
    static int fuserFadeMinimumOpacity;
    static bool drawPlayerEquip;
    static bool drawHandItem;
    // 0 = off, 1 = all valid sources, 2 = PMCs and player scavs only.
    static int aimOverlayAlert;
    static int drawCorpseDist;
    static bool drawGrenades;
    static int drawGrenadesDist;
    static bool drawTripwires;
    static int drawTripwiresDist;
    static bool drawLoot;
    static bool drawCorpse;
    static bool drawQuestHelper;
    static int drawLootDist;
    static int drawContainerDist;
    static int drawQuestLootDist;
    static int drawWishlistLootDist;
    static int drawValueLootDist;
    static bool drawBoxPlayers;
    static bool drawHealthPlayers;
    static glm::vec2 gameRes;
    static int gameResInt;
    static bool drawSkeletons;
    static bool drawCrosshair;
    // 0 = dot/circle, 1 = cross.
    static int crosshairType;
    static int crosshairSize;
    static bool drawHeadDot;
    static float headDotSize;
    static bool drawFireportLine;
    static bool runEsp;
    static int drawExfilDist;
    static bool drawExfil;
    static bool drawSecretExfils;
    static bool drawTransitExfils;

    [[nodiscard]] static int getPlayerDrawDistance(const Player& player);
    [[nodiscard]] static int getMaximumPlayerDrawDistance();
    [[nodiscard]] static int getLootDrawDistance(const LootEntity& loot);
    [[nodiscard]] static float getFuserDistanceOpacity(float distance);
};

struct aimGlobals {
    static bool aimEnabled;
    static bool predictionEnabled;
    static float aimFOV;
    static int aimDistance;
    static boneListIndexes aiBone;
    static boneListIndexes pmcBone;
    static TargetMode targetMode;
    static bool targetLock;
    static bool aimClosestBoneToFireport;
    static bool aimWeightedBoneZones;
    static int headZonePercent;
    static int centerZonePercent;
    static int lowerZonePercent;
    static bool aiIgnoreClosestBone;
    static bool pmcIgnoreClosestBone;
    static float aimSmooth;
    static float aimSpeedPixelsPerSecond;
    static float aimDeadzonePixels;
    static bool showAimFovRing;
    static bool highlightTargetedPlayer;
    static glm::vec4 targetedPlayerColour;
};

std::uint64_t GetActiveAimTargetInstance();

struct coloursGlobals {
    static glm::vec4 playerPMC;
    static glm::vec4 playerScav;
    static glm::vec4 playerAI;
    static glm::vec4 playerBoss;
    static glm::vec4 playerBlackDiv;
    static glm::vec4 aiBTR;
    static glm::vec4 playerWatched;
    static glm::vec4 playerFriendly;
    static glm::vec4 playerLocal;
    static glm::vec4 playerSkeleton;
    static glm::vec4 playerCorpse;
    static glm::vec4 playerGroupLine;
    static glm::vec4 grenades;
    static glm::vec4 tripwires;
    static glm::vec4 exfils;
    static glm::vec4 questMarker;
    static glm::vec4 crosshair;
    static glm::vec4 fovCircle;
    static glm::vec4 questColour;
    static glm::vec4 wishListColour;
    static glm::vec4 valueLootColour;
    static glm::vec4 containerColour;
};

struct keyGlobals {
    static WindowsKey aimKey;
    static WindowsKey toggleAim;
    static WindowsKey toggleFollow;
    static WindowsKey followPlayerInFov;
    static WindowsKey battleMode;
    static WindowsKey toggleRadarMinView;
};

struct lootGlobals {
    static bool enableQuestLoot;
    static bool enableWishListLoot;
    static bool enableValueLoot;
    static bool showLootValue;
    static int lootValuePriceSource;
    static std::vector<std::string> selectedLootCategories;
    static glm::vec4 categoryLootColour;
    static bool hideSearched;
    static int containerDistance;
    static int valueLootFrom;
    static int valueLootFromEquip;
    static bool drawDrawer;
    static bool drawDuffle;
    static bool drawSafe;
    static bool drawWeaponBox;
    static bool drawTechCrate;
    static bool drawRationCrate;
    static bool drawMedicalCrate;
    static bool drawJacket;
    static bool drawMedPackage;
    static bool drawMedBox;
    static bool drawToolbox;
    static bool drawGrenadeBox;
    static bool drawBuriedStash;
    static bool drawGroundCache;
    static bool drawWoodenCrate;
    static bool drawSuitcase;
    static bool drawAmmoBox;
    static bool drawDeadBody;
    static bool drawPCBlock;
    static bool drawRegister;
    static bool drawAirDrops;
};

struct writeGlobals {
    static bool infStam;
};
