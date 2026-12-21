#include "includes.h"
#include "globals.h"
#include "../Tarkov/GameWorld/Player/Player.h"
#include "../Tarkov/GameWorld/Loot/LootEntity.h"

#include <algorithm>


//define globals
std::string globals::appVersion =  "1.0.53";
std::string globals::latestAppVersion = "";
bool globals::showVersionMismatchWarning = false;
float globals::appTextScale = 1.f;
float globals::appWindowAlpha = 0.7f;
float globals::appRadarMaxFPS = 60.f;
bool globals::appMaximizeWindow = true;
bool globals::appHideTitlebar = false;
bool globals::useMeatyJsonMirror = true;
std::string globals::dogTagAPIKey = "";
WidgetWindowSettings globals::lootWidgetWindow{};
WidgetWindowSettings globals::exfilWidgetWindow{};
WidgetWindowSettings globals::topLootWidgetWindow{};
WidgetWindowSettings globals::playersWidgetWindow{};
WidgetWindowSettings globals::settingsWindow{};
WidgetWindowSettings globals::fuserSettingsWindow{};
WidgetWindowSettings globals::inputDeviceWindow{};
WidgetWindowSettings globals::lootFiltersWindow{};
WidgetWindowSettings globals::questsWindow{};
WidgetWindowSettings globals::watchListWindow{};
WidgetWindowSettings globals::debugWindow{};

std::string globals::radarSubText = "";

double globals::taskPlayers = 20;
double globals::taskPlayerPositions = 8;
double globals::taskPlayersBones = 16;
double globals::taskStaticVisibility = 250;
double globals::taskGrenades = 100;
double globals::taskPlayersEquipment = 1000;
double globals::taskPlayerMetadata = 250;
double globals::taskExfil = 5000;
double globals::taskLoot = 3000;
double globals::taskCorpseLootRefresh = 100;
double globals::taskQuest = 7000;
double globals::taskWishManager = 1000;
double globals::taskTripWire = 100;
double globals::taskKeyManager = 25;
double globals::taskCamera = 1;
double globals::taskFireport = 8;
double globals::taskMemoryManager = 100;
double globals::taskRaidMonitor = 800;
double globals::taskAim = 1;

// App menu settings/status
bool appMenu::appSettings = false;
bool appMenu::appLootFilters = false;
bool appMenu::appFuser = false;
bool appMenu::appInputDevice = false;
bool appMenu::appQuests = false;
bool appMenu::appWatchList = false;

bool appMenu::widgetPlayers = true;
bool appMenu::widgetTopLoot = false;
bool appMenu::widgetExfil = false;
bool appMenu::widgetExfil_Scav = false;
bool appMenu::widgetLoot = false;
bool appMenu::widgetDebug = false;

// mapGlobals struct defaults/current values
std::atomic<MapFollowMode> mapGlobals::followMode = MapFollowMode::Local;
std::atomic_uint64_t mapGlobals::followPlayerInstance = 0;
glm::vec3 mapGlobals::focusPoint = glm::vec3(0, 0, 0);
std::mutex mapGlobals::focusPointMutex;
glm::vec3 mapGlobals::lootFocusRippleLocation = glm::vec3(0, 0, 0);
std::chrono::steady_clock::time_point mapGlobals::lootFocusRippleUntil{};

glm::vec3 mapGlobals::getFocusPoint()
{
    std::scoped_lock lock(focusPointMutex);
    return focusPoint;
}

void mapGlobals::setFocusPoint(const glm::vec3& point)
{
    std::scoped_lock lock(focusPointMutex);
    focusPoint = point;
}

void mapGlobals::clearFocusPoint()
{
    setFocusPoint({0.f, 0.f, 0.f});
}

bool mapGlobals::isFollowing()
{
    return followMode.load(std::memory_order_relaxed) != MapFollowMode::Free;
}

bool mapGlobals::isFollowingLocal()
{
    return followMode.load(std::memory_order_relaxed) == MapFollowMode::Local;
}

bool mapGlobals::isFollowingPlayer(std::uint64_t instance)
{
    return instance != 0 && followMode.load(std::memory_order_relaxed) == MapFollowMode::Player && followPlayerInstance.load(std::memory_order_relaxed) == instance;
}

void mapGlobals::setFree()
{
    followPlayerInstance.store(0, std::memory_order_relaxed);
    followMode.store(MapFollowMode::Free, std::memory_order_relaxed);
}

void mapGlobals::setFollowLocal()
{
    followPlayerInstance.store(0, std::memory_order_relaxed);
    followMode.store(MapFollowMode::Local, std::memory_order_relaxed);
}

void mapGlobals::setFollowPlayer(std::uint64_t instance)
{
    if (instance == 0)
    {
        setFree();
        return;
    }

    followPlayerInstance.store(instance, std::memory_order_relaxed);
    followMode.store(MapFollowMode::Player, std::memory_order_relaxed);
}

void mapGlobals::toggleFollowLocal()
{
    if (isFollowingLocal())
        setFree();
    else
        setFollowLocal();
}

void mapGlobals::startLootFocusRipple(const glm::vec3& location)
{
    lootFocusRippleLocation = location;
    lootFocusRippleUntil = std::chrono::steady_clock::now() + std::chrono::seconds(5);
}

// gameGlobals struct
bool gameGlobals::gameRunning = false;
bool gameGlobals::inHideout = false;

bool hideoutGlobals::gymEnabled = false;
bool hideoutGlobals::gymAutoClick = false;
bool hideoutGlobals::neededLootFilterEnabled = false;
glm::vec4 hideoutGlobals::neededLootFilterColour = glm::vec4(1.0f, 0.55f, 0.15f, 1.0f);


// appGlobals struct
std::atomic_bool appGlobals::runRadar = false;
std::atomic_bool appGlobals::runThreads = false;

// memoryGlobals struct
std::atomic_bool memoryGlobals::dmaConnected{ false };
std::atomic_bool memoryGlobals::processFound{ false };
bool memoryGlobals::dmaAutoConnect = false;
bool memoryGlobals::dmaCloseAll = true;
bool memoryGlobals::dmaShowStats = true;
int memoryGlobals::lootInitSpeed = 3;
int memoryGlobals::lootUpdateSpeed = 3;

std::chrono::milliseconds memoryGlobals::getLootUpdateInterval()
{
    switch (std::clamp(lootUpdateSpeed, 1, 5))
    {
    case 1: return std::chrono::seconds(10);
    case 2: return std::chrono::seconds(6);
    case 4: return std::chrono::seconds(2);
    case 5: return std::chrono::seconds(1);
    default: return std::chrono::seconds(3);
    }
}

void memoryGlobals::applyLootUpdateSpeed()
{
    lootUpdateSpeed = std::clamp(lootUpdateSpeed, 1, 5);
    globals::taskLoot = static_cast<double>(getLootUpdateInterval().count());
}


bool radarGlobals::minimalView = false;
bool radarGlobals::drawLoot = false;
bool radarGlobals::drawQuestHelper = false;
bool radarGlobals::drawGrenades = false;
bool radarGlobals::drawTripwires = false;
bool radarGlobals::drawTripwireLine = true;
bool radarGlobals::drawExfils = false;
bool radarGlobals::drawSecretExfils = true;
bool radarGlobals::drawTransitExfils = true;
int radarGlobals::localAimLine = 100;
int radarGlobals::friendAimLine = 100;
int radarGlobals::enemyAimLine = 100;
bool radarGlobals::drawAimLineTargets = true;
float radarGlobals::aimLineTargetAngle = 7.5f;
int radarGlobals::aimLineTargetMaxDistance = 1000;
bool radarGlobals::getPlayerEquip = false;
bool radarGlobals::drawPlayerEquip = false;
bool radarGlobals::drawHandItem = true;
bool radarGlobals::getPlayerStats = false;
int radarGlobals::tarkovDevDataMode = 1;
float radarGlobals::textScale = 1.0f;
float radarGlobals::markerScale = 1.0f;
int radarGlobals::fontIndex = 0;
bool radarGlobals::fontBold = true;

bool espGlobals::espEnabled = false;
int espGlobals::drawPmcDist = 200;
int espGlobals::drawPScavDist = 200;
int espGlobals::drawScavDist = 200;
int espGlobals::drawBossDist = 200;
int espGlobals::drawUsecDist = 200;
bool espGlobals::fuserDistanceFadeEnabled = false;
int espGlobals::fuserFadeStartDistance = 100;
int espGlobals::fuserFadeEndDistance = 200;
int espGlobals::fuserFadeMinimumOpacity = 20;
bool espGlobals::drawPlayerEquip = false;
bool espGlobals::drawHandItem = true;
int espGlobals::aimOverlayAlert = 1;
int espGlobals::drawCorpseDist = 100;
bool espGlobals::drawGrenades = false;
int espGlobals::drawGrenadesDist = 100;
bool espGlobals::drawTripwires = false;
int espGlobals::drawTripwiresDist = 100;
bool espGlobals::drawLoot = false;
bool espGlobals::drawCorpse = false;
int espGlobals::drawLootDist = 40;
int espGlobals::drawContainerDist = 250;
int espGlobals::drawQuestLootDist = 40;
int espGlobals::drawWishlistLootDist = 40;
int espGlobals::drawValueLootDist = 40;
bool espGlobals::drawQuestHelper = false;
bool espGlobals::drawBoxPlayers = false;
bool espGlobals::drawHealthPlayers = false;

glm::vec2 espGlobals::gameRes = glm::vec2(1920.f, 1080.f);
int espGlobals::gameResInt = 0;
bool espGlobals::drawSkeletons = false;
bool espGlobals::drawCrosshair = false;
int espGlobals::crosshairType = 0;
int espGlobals::crosshairSize = 2;
bool espGlobals::drawHeadDot = false;
float espGlobals::headDotSize = 1.5f;
bool espGlobals::drawFireportLine = true;
bool espGlobals::runEsp = false;
int espGlobals::drawExfilDist = 1000;
bool espGlobals::drawExfil = true;
bool espGlobals::drawSecretExfils = true;
bool espGlobals::drawTransitExfils = true;

int espGlobals::getPlayerDrawDistance(const Player& player)
{
    if (player.isPlayerScav)
        return drawPScavDist;

    if (player.isPlayer && !player.isAi)
        return drawPmcDist;

    if (player.isBoss)
        return drawBossDist;

    const bool isSavageAi =
        player.isAi &&
        !player.isPlayer &&
        !player.isPlayerScav &&
        (static_cast<std::uint32_t>(player.playerSide) &
            static_cast<std::uint32_t>(EPlayerSide::Savage)) != 0;

    if (isSavageAi && player.name == "Usec")
        return drawUsecDist;

    return drawScavDist;
}

int espGlobals::getMaximumPlayerDrawDistance()
{
    return (std::max)({
        drawPmcDist,
        drawPScavDist,
        drawScavDist,
        drawBossDist,
        drawUsecDist
    });
}

float espGlobals::getFuserDistanceOpacity(float distance)
{
    if (!fuserDistanceFadeEnabled || !std::isfinite(distance))
        return 1.0f;

    const float start = static_cast<float>(std::max(0, fuserFadeStartDistance));
    const float end = static_cast<float>(std::max(fuserFadeStartDistance + 1, fuserFadeEndDistance));
    const float minimum = std::clamp(static_cast<float>(fuserFadeMinimumOpacity) / 100.0f, 0.0f, 1.0f);

    const float linear = std::clamp((distance - start) / (end - start), 0.0f, 1.0f);
    const float smooth = linear * linear * (3.0f - 2.0f * linear);
    return 1.0f + (minimum - 1.0f) * smooth;
}

int espGlobals::getLootDrawDistance(const LootEntity& loot)
{
    if (loot.filterFuserDistance >= 0)
        return loot.filterFuserDistance;

    if (loot.isContainer())
        return drawContainerDist;

    if (loot.isCorpse())
        return drawCorpseDist;

    if (loot.isQuestItem() || loot.filterMatch == LootFilterMatch::Quest)
        return drawQuestLootDist;

    if (loot.filterMatch == LootFilterMatch::Wishlist)
        return drawWishlistLootDist;

    if (loot.filterMatch == LootFilterMatch::Value)
        return drawValueLootDist;

    return drawLootDist;
}

bool aimGlobals::aimEnabled = false;
bool aimGlobals::predictionEnabled = false;
float aimGlobals::aimFOV = 50.f;
int aimGlobals::aimDistance = 100;
boneListIndexes aimGlobals::aiBone = boneListIndexes::Head;
boneListIndexes aimGlobals::pmcBone = boneListIndexes::Head;
TargetMode aimGlobals::targetMode = TargetMode::FOV;
bool aimGlobals::targetLock = false;
bool aimGlobals::aimClosestBoneToFireport = false;
bool aimGlobals::aimWeightedBoneZones = false;
int aimGlobals::headZonePercent = 20;
int aimGlobals::centerZonePercent = 75;
int aimGlobals::lowerZonePercent = 5;
bool aimGlobals::aiIgnoreClosestBone = false;
bool aimGlobals::pmcIgnoreClosestBone = false;
float aimGlobals::aimSmooth = 4.f;
float aimGlobals::aimSpeedPixelsPerSecond = 1200.f;
float aimGlobals::aimDeadzonePixels = 2.5f;
bool aimGlobals::showAimFovRing = true;
bool aimGlobals::highlightTargetedPlayer = false;
glm::vec4 aimGlobals::targetedPlayerColour = glm::vec4(1.0f, 0.18f, 0.12f, 1.0f);



glm::vec4 coloursGlobals::playerPMC = { 1,1,1,1 };
glm::vec4 coloursGlobals::playerScav = { 1,1,1,1 };
glm::vec4 coloursGlobals::playerAI = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::playerBoss = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::playerBlackDiv = glm::vec4(0.75f, 0.10f, 0.95f, 1.0f);
glm::vec4 coloursGlobals::aiBTR = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::playerWatched = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::playerFriendly = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::playerLocal = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::playerSkeleton = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::playerCorpse = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::playerGroupLine = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::grenades = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::tripwires = glm::vec4(1, 0.3f, 0, 1);
glm::vec4 coloursGlobals::exfils = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::questMarker = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::crosshair = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::fovCircle = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::questColour = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::wishListColour = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::valueLootColour = glm::vec4(1, 1, 1, 1);
glm::vec4 coloursGlobals::containerColour = glm::vec4(1, 1, 1, 1);

WindowsKey keyGlobals::aimKey = WindowsKey::LeftControl;
WindowsKey keyGlobals::toggleAim = WindowsKey::None;
WindowsKey keyGlobals::toggleFollow = WindowsKey::Enter;
WindowsKey keyGlobals::followPlayerInFov = WindowsKey::F10;
WindowsKey keyGlobals::battleMode = WindowsKey::F12;
WindowsKey keyGlobals::toggleRadarMinView = WindowsKey::F11;

bool lootGlobals::enableQuestLoot = false;
bool lootGlobals::enableWishListLoot = false;
bool lootGlobals::enableValueLoot = false;
bool lootGlobals::showLootValue = false;
int lootGlobals::lootValuePriceSource = 0;
std::vector<std::string> lootGlobals::selectedLootCategories;
glm::vec4 lootGlobals::categoryLootColour = glm::vec4(1, 1, 1, 1);
bool lootGlobals::hideSearched = false;
int lootGlobals::containerDistance = 250;
int lootGlobals::valueLootFrom = 500000;
int lootGlobals::valueLootFromEquip = 500000;
bool lootGlobals::drawDrawer = false;
bool lootGlobals::drawDuffle = false;
bool lootGlobals::drawSafe = false;
bool lootGlobals::drawWeaponBox = false;
bool lootGlobals::drawTechCrate = false;
bool lootGlobals::drawRationCrate = false;
bool lootGlobals::drawMedicalCrate = false;
bool lootGlobals::drawJacket = false;
bool lootGlobals::drawMedPackage = false;
bool lootGlobals::drawMedBox = false;
bool lootGlobals::drawToolbox = false;
bool lootGlobals::drawGrenadeBox = false;
bool lootGlobals::drawBuriedStash = false;
bool lootGlobals::drawGroundCache = false;
bool lootGlobals::drawWoodenCrate = false;
bool lootGlobals::drawSuitcase = false;
bool lootGlobals::drawAmmoBox = false;
bool lootGlobals::drawDeadBody = false;
bool lootGlobals::drawPCBlock = false;
bool lootGlobals::drawRegister = false;
bool lootGlobals::drawAirDrops = false;
