#include "includes.h"
#include "../memory/Memory.h"
#include "debug.h"
#include "globals.h"
#include "perfMonitor.h"
#include "SupportDiagnostics.h"

#include "../external/glm/glm.hpp"
#include "../external/glm/gtc/matrix_access.hpp"
#include "maps.h"
#include "../Tarkov/GameWorld/MainGame.h"
#include "../Tarkov/GameWorld/Loot/Loot.h"
#include "../Web/TarkovDev/TarkovDevClient.h"
#include "../Web/WebRadar/WebRadar.h"
#include "../Tarkov/GameWorld/RegisteredPlayers.h"
#include "draw.h"
#include "config.h"
#include "Appearance.h"
#include "DxRenderWindow.h"
#include "fuserRender.h"
#include "../Tarkov/GameWorld/Exits/Exfil.h"
#include "../Tarkov/GameWorld/QuestManager.h"
#include "../Tarkov/GameWorld/Loot/WishList.h"
#include "../Web/MeatyAPI/DogTagAPI.h"
#include "../Core/InputDevice.h"
#include "menuLayout.h"
#include "../Tarkov/GameWorld/Player/WatchList.h"
#include "aimview.h"
#include "Widgets/LootWidget.h"
#include "Widgets/MapWidget.h"
#include "Widgets/QuestWidget.h"
#include "Widgets/FuserWidget.h"
#include "../Tarkov/Features/Visibility/AtlasVisibility.h"
#include "../Tarkov/Features/Hideout/HideoutOverview.h"
#include "../Tarkov/Features/Hideout/Gym.h"
#include "../Core/KeyManager/KeyManager.h"
#include "../Core/Offsets/EftOffsetService.h"
#include "../Core/Offsets/UnityOffsetService.h"
#include "../resource.h"

#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <limits>
#include <sstream>
#include <unordered_set>

namespace
{
constexpr int RadarFontFamilyCount = 3;
constexpr int RadarFontWeightCount = 2;
constexpr float RadarFontSize = 18.0f;
constexpr float RadarCounterFontSize = 17.0f;
constexpr double RadarNoticeHoldSeconds = 5.0;
constexpr double RadarNoticeFadeSeconds = 0.75;

const char* const RadarFontNames[RadarFontFamilyCount] = {"Segoe UI", "Arial", "Tahoma"};

ImFont* radarFonts[RadarFontFamilyCount][RadarFontWeightCount] = {};

bool IsRaidActiveForGym()
{
    return appGlobals::runThreads.load(std::memory_order_acquire);
}

void UpdateGymDiagnostics()
{
    static bool wasEnabled = false;
    static bool wasInRaid = false;
    static GymSnapshot previousState{};

    const bool inRaid = IsRaidActiveForGym();
    const bool dmaReady = memoryGlobals::dmaConnected.load(std::memory_order_acquire) &&
                          memoryGlobals::processFound.load(std::memory_order_acquire) && !mem.IsInitRunning();
    const bool inputDeviceReady = inputDevice.IsConnected();

    if (hideoutGlobals::gymAutoClick && !inputDeviceReady)
        hideoutGlobals::gymAutoClick = false;

    hideoutGlobals::gymEnabled = hideoutGlobals::gymAutoClick;
    const bool enabled = hideoutGlobals::gymEnabled;

    HIDEOUT_OVERVIEW.Configure(inRaid, dmaReady);
    GYM.Configure(enabled, enabled && inputDeviceReady, inRaid, dmaReady);
    const GymSnapshot state = GYM.GetSnapshot();

    if (!enabled)
    {
        if (wasEnabled)
            LOGS.logInfo("[Gym] Disabled");
        wasEnabled = false;
        wasInRaid = inRaid;
        previousState = {};
        return;
    }

    if (!wasEnabled)
        LOGS.logInfo("[Gym] Enabled");
    wasEnabled = true;

    if (inRaid)
    {
        if (!wasInRaid)
            LOGS.logInfo("[Gym] Suspended because raid became active");
        wasInRaid = true;
        previousState = {};
        return;
    }

    wasInRaid = false;

    if (!dmaReady)
    {
        previousState = {};
        return;
    }

    if (!previousState.hideoutAreaValid && state.hideoutAreaValid)
        LOGS.logInfo("[Gym] Hideout marker found: ", state.hideoutClassName);
    if (!previousState.controllerValid && state.controllerValid)
        LOGS.logInfo("[Gym] QTEController found");
    if (!previousState.shrinkingCircleValid && state.shrinkingCircleValid)
        LOGS.logInfo("[Gym] ShrinkingCircleQTE candidate found via ", state.circleResolver);
    if (!previousState.directObjectScanAttempted && state.directObjectScanAttempted)
        LOGS.logInfo("[Gym] Static QTE path unavailable; enabled Unity active-object fallback");
    if (previousState.shrinkingCircleValid && !state.shrinkingCircleValid)
        LOGS.logInfo("[Gym] QTE ended");
    if (state.controllerValid && !state.spawnedListValid && (!previousState.controllerValid || previousState.spawnedListValid))
        LOGS.logWarn("[Gym] Resolver failed at spawnedQtes");

    previousState = state;
}

void GymValueLabel(const char* label)
{
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextUnformatted(label);
    ImGui::TableSetColumnIndex(1);
}

void GymAddressRow(const char* label, std::uint64_t address)
{
    GymValueLabel(label);
    ImGui::Text("0x%016llX", static_cast<unsigned long long>(address));
}

void GymBoolRow(const char* label, bool value)
{
    GymValueLabel(label);
    ImGui::TextUnformatted(value ? "Yes" : "No");
}

void GymStageRow(const char* label, bool valid, bool waiting)
{
    GymValueLabel(label);
    const ImVec4 colour = valid ? ImVec4(0.20f, 1.00f, 0.35f, 1.00f)
                         : waiting ? ImVec4(1.00f, 0.75f, 0.20f, 1.00f)
                                   : ImVec4(1.00f, 0.25f, 0.25f, 1.00f);
    ImGui::TextColored(colour, "%s", valid ? "OK" : waiting ? "WAITING" : "FAIL");
}

ImVec4 HideoutStatusColour(std::int32_t status)
{
    if (status == 9)
        return ImVec4(0.35f, 0.82f, 1.00f, 1.00f);
    if (status == 2 || status == 4 || status == 6 || status == 8)
        return ImVec4(0.20f, 1.00f, 0.35f, 1.00f);
    if (status == 3 || status == 7 || status == 10)
        return ImVec4(0.98f, 0.72f, 0.22f, 1.00f);
    return ImVec4(0.72f, 0.72f, 0.70f, 1.00f);
}

ImVec4 HideoutScanColour(HideoutScanState state)
{
    switch (state)
    {
    case HideoutScanState::Complete: return ImVec4(0.20f, 1.00f, 0.35f, 1.00f);
    case HideoutScanState::Queued:
    case HideoutScanState::Scanning: return ImVec4(1.00f, 0.75f, 0.20f, 1.00f);
    case HideoutScanState::Failed:
    case HideoutScanState::Unavailable: return ImVec4(1.00f, 0.30f, 0.28f, 1.00f);
    default: return ImVec4(0.62f, 0.62f, 0.60f, 1.00f);
    }
}

std::string HideoutNumber(std::int64_t value)
{
    std::string text = std::to_string(value);
    const std::size_t start = !text.empty() && text.front() == '-' ? 1 : 0;
    for (std::ptrdiff_t position = static_cast<std::ptrdiff_t>(text.size()) - 3; position > static_cast<std::ptrdiff_t>(start); position -= 3)
        text.insert(static_cast<std::size_t>(position), 1, ',');
    return text;
}

std::string HideoutJoinZones(const std::vector<std::string>& zones)
{
    std::string result;
    for (const std::string& zone : zones)
    {
        if (!result.empty())
            result += ", ";
        result += zone;
    }
    return result;
}

std::string HideoutRequirementDescription(const HideoutRequirementInfo& requirement)
{
    std::ostringstream text;
    switch (requirement.kind)
    {
    case HideoutRequirementKind::Item:
    case HideoutRequirementKind::Tool:
        text << requirement.itemName;
        break;
    case HideoutRequirementKind::Area:
        text << HideoutAreaName(requirement.requiredArea) << " level " << requirement.requiredLevel;
        break;
    case HideoutRequirementKind::Skill:
        text << (requirement.skillName.empty() ? "Skill" : requirement.skillName) << " level " << requirement.skillLevel;
        break;
    case HideoutRequirementKind::TraderLoyalty:
        text << (requirement.traderId.empty() ? "Trader" : requirement.traderId) << " loyalty " << requirement.loyaltyLevel;
        break;
    case HideoutRequirementKind::TraderUnlock:
        text << (requirement.traderId.empty() ? "Trader unlocked" : requirement.traderId);
        break;
    default:
        text << (requirement.runtimeClass.empty() ? HideoutRequirementKindName(requirement.kind) : requirement.runtimeClass);
        break;
    }
    return text.str();
}

void HideoutMetricCard(const char* id, const char* label, const std::string& value, const ImVec4& accent, float width)
{
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(accent.x * 0.12f, accent.y * 0.12f, accent.z * 0.12f, 0.82f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(accent.x, accent.y, accent.z, 0.45f));
    ImGui::BeginChild(id, ImVec2(width, 66.0f), true);
    ImGui::TextDisabled("%s", label);
    ImGui::TextColored(accent, "%s", value.c_str());
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
}

void DrawHideoutRequirements(const HideoutZoneInfo& zone)
{
    if (zone.maxLevel)
    {
        ImGui::TextColored(ImVec4(0.35f, 0.82f, 1.00f, 1.00f), "This zone is at maximum level.");
        return;
    }
    if (!zone.nextStageValid)
    {
        ImGui::TextDisabled("No readable next-stage data was found for this zone.");
        return;
    }
    if (zone.requirements.empty())
    {
        ImGui::TextDisabled("The next stage has no listed requirements.");
        return;
    }

    if (ImGui::BeginTable("##zoneRequirements", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp |
                                                    ImGuiTableFlags_ScrollY, ImVec2(0.0f, 300.0f)))
    {
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, 62.0f);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 96.0f);
        ImGui::TableSetupColumn("Requirement", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Owned", ImGuiTableColumnFlags_WidthFixed, 62.0f);
        ImGui::TableSetupColumn("Required", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableHeadersRow();
        for (const HideoutRequirementInfo& requirement : zone.requirements)
        {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextColored(requirement.fulfilled ? ImVec4(0.20f, 1.00f, 0.35f, 1.00f) : ImVec4(1.00f, 0.48f, 0.25f, 1.00f),
                               "%s", requirement.fulfilled ? "READY" : "NEEDED");
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(HideoutRequirementKindName(requirement.kind));
            ImGui::TableSetColumnIndex(2);
            const std::string description = HideoutRequirementDescription(requirement);
            ImGui::TextUnformatted(description.c_str());
            if (!requirement.itemTemplateId.empty() && ImGui::IsItemHovered())
                ImGui::SetTooltip("Template: %s\nRuntime: %s\nAddress: 0x%016llX", requirement.itemTemplateId.c_str(), requirement.runtimeClass.c_str(),
                                  static_cast<unsigned long long>(requirement.address));
            ImGui::TableSetColumnIndex(3);
            if (requirement.kind == HideoutRequirementKind::Item || requirement.kind == HideoutRequirementKind::Tool)
                ImGui::Text("%d", requirement.currentCount);
            else
                ImGui::TextUnformatted("-");
            ImGui::TableSetColumnIndex(4);
            if (requirement.kind == HideoutRequirementKind::Item || requirement.kind == HideoutRequirementKind::Tool)
                ImGui::Text("%d", requirement.requiredCount);
            else
                ImGui::TextUnformatted("-");
        }
        ImGui::EndTable();
    }
}

ImFont* GetSelectedRadarFont()
{
    const int fontIndex = std::clamp(radarGlobals::fontIndex, 0, RadarFontFamilyCount - 1);
    const int weightIndex = radarGlobals::fontBold ? 1 : 0;
    return radarFonts[fontIndex][weightIndex];
}

void ApplyRadarWindowSettings(HWND window)
{
    if (window == nullptr)
        return;

    LONG_PTR style = ::GetWindowLongPtrW(window, GWL_STYLE);
    style |= WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    if (globals::appHideTitlebar)
        style &= ~WS_CAPTION;
    else
        style |= WS_CAPTION;

    ::SetWindowLongPtrW(window, GWL_STYLE, style);
    ::SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    ::ShowWindow(window, globals::appMaximizeWindow ? SW_MAXIMIZE : SW_RESTORE);
}

std::string fitRadarNoticeLine(ImFont* font, float fontSize, std::string text, float maxWidth, bool addEllipsis)
{
    const char* suffix = addEllipsis ? "..." : "";
    while (!text.empty() && font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, (text + suffix).c_str()).x > maxWidth)
    {
        std::size_t eraseAt = text.size() - 1;
        while (eraseAt > 0 && (static_cast<unsigned char>(text[eraseAt]) & 0xC0) == 0x80)
            --eraseAt;
        text.erase(eraseAt);
    }
    return text + suffix;
}

std::string wrapRadarNotice(ImFont* font, float fontSize, const std::string& text, float maxWidth)
{
    std::istringstream words(text);
    std::vector<std::string> lines(1);
    std::string word;
    bool truncated = false;

    while (words >> word)
    {
        std::string& line = lines.back();
        const std::string candidate = line.empty() ? word : line + " " + word;
        if (font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, candidate.c_str()).x <= maxWidth)
        {
            line = candidate;
            continue;
        }

        if (line.empty())
        {
            line = fitRadarNoticeLine(font, fontSize, word, maxWidth, false);
            truncated = line != word;
            if (truncated)
                break;
            continue;
        }

        if (lines.size() == 1)
        {
            lines.emplace_back();
            lines.back() = fitRadarNoticeLine(font, fontSize, word, maxWidth, false);
            truncated = lines.back() != word;
            if (truncated)
                break;
            continue;
        }

        truncated = true;
        break;
    }

    if (lines.front().empty())
        return {};
    if (truncated)
        lines.back() = fitRadarNoticeLine(font, fontSize, lines.back(), maxWidth, true);
    return lines.size() == 1 ? lines.front() : lines.front() + "\n" + lines.back();
}

void renderRadarNotice()
{
    const std::optional<RadarNotice> notice = LOGS.getRadarNotice(RadarNoticeHoldSeconds + RadarNoticeFadeSeconds);
    if (!notice || notice->ageSeconds < 0.0 || notice->ageSeconds >= RadarNoticeHoldSeconds + RadarNoticeFadeSeconds)
        return;

    ImFont* font = GetSelectedRadarFont();
    if (font == nullptr)
        font = ImGui::GetFont();

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float fontSize = font->FontSize;
    const float maxTextWidth = std::max(40.0f, std::min(760.0f, viewport->WorkSize.x - 64.0f));
    const std::string displayText = wrapRadarNotice(font, fontSize, notice->text, maxTextWidth);
    if (displayText.empty())
        return;

    float opacity = 1.0f;
    if (notice->ageSeconds > RadarNoticeHoldSeconds)
        opacity = 1.0f - static_cast<float>((notice->ageSeconds - RadarNoticeHoldSeconds) / RadarNoticeFadeSeconds);

    const ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, displayText.c_str());
    const ImVec2 boxSize(textSize.x + 36.0f, textSize.y + 24.0f);
    const ImVec2 boxMin(viewport->WorkPos.x + (viewport->WorkSize.x - boxSize.x) * 0.5f, viewport->WorkPos.y + viewport->WorkSize.y - boxSize.y - 10.0f);
    const ImVec2 boxMax(boxMin.x + boxSize.x, boxMin.y + boxSize.y);
    const ImVec2 textPos(boxMin.x + 18.0f, boxMin.y + 12.0f);
    ImDrawList* drawList = ImGui::GetForegroundDrawList(viewport);
    ImU32 textColour = IM_COL32(255, 255, 255, static_cast<int>(255.0f * opacity));

    if (notice->colour == NoticeColour::RED)
        textColour = IM_COL32(255, 62, 68, static_cast<int>(255.0f * opacity));
    else if (notice->colour == NoticeColour::GREEN)
        textColour = IM_COL32(74, 222, 128, static_cast<int>(255.0f * opacity));

    drawList->AddRectFilled(boxMin, boxMax, IM_COL32(54, 5, 9, static_cast<int>(230.0f * opacity)), 9.0f);
    drawList->AddRect(boxMin, boxMax, IM_COL32(255, 44, 55, static_cast<int>(255.0f * opacity)), 9.0f, 0, 2.0f);
    drawList->AddText(font, fontSize, textPos, textColour, displayText.c_str());
}

void renderRadarPlayerCounts()
{
    struct PlayerCounts
    {
        size_t pmcs{};
        size_t playerScavs{};
        size_t scavs{};
        size_t bosses{};
        size_t usecs{};
        size_t blackDivision{};
    } counts;

    const PlayerSnapshot cacheSnapshot = registeredPlayers.getCacheSnapshot();

    for (const Player& player : *cacheSnapshot)
    {
        if (!Utils::valid_pointer(player.instance) || player.isLocal || player.isDead || player.hasExfiled)
        {
            continue;
        }

        if (player.isBlackDivision)
        {
            ++counts.blackDivision;
            continue;
        }

        if (player.isBoss)
        {
            ++counts.bosses;
            continue;
        }

        if (player.isPlayerScav)
        {
            ++counts.playerScavs;
            continue;
        }

        if (player.isAi && player.name == "Usec")
        {
            ++counts.usecs;
            continue;
        }

        if (player.isAi && !player.isBTR)
        {
            ++counts.scavs;
            continue;
        }

        if (player.isPlayer && !player.isAi)
            ++counts.pmcs;
    }

    struct Counter
    {
        size_t count{};
        const char* tooltip{};
        glm::vec4 colour{};
    };

    const Counter counters[] = {
        {counts.pmcs, "PMC Players", coloursGlobals::playerPMC},  {counts.playerScavs, "Player Scav", coloursGlobals::playerScav},
        {counts.scavs, "Scav", coloursGlobals::playerAI},         {counts.bosses, "Boss", coloursGlobals::playerBoss},
        {counts.usecs, "USEC Raiders", coloursGlobals::playerAI}, {counts.blackDivision, "Black Division", coloursGlobals::playerBlackDiv}};

    constexpr float boxWidth = 34.0f;
    constexpr float boxHeight = 28.0f;
    constexpr float boxSpacing = 2.0f;
    constexpr float topMargin = 12.0f;
    constexpr ImU32 boxBackground = IM_COL32(17, 19, 22, 235);
    constexpr ImU32 boxBorder = IM_COL32(71, 74, 74, 235);

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    ImFont* font = ImGui::GetFont();
    const ImVec2 windowPosition = ImGui::GetWindowPos();
    const ImVec2 windowSize = ImGui::GetWindowSize();
    const float totalWidth = (boxWidth * IM_ARRAYSIZE(counters)) + (boxSpacing * (IM_ARRAYSIZE(counters) - 1));
    const float startX = windowPosition.x + ((windowSize.x - totalWidth) * 0.5f);
    const float topY = windowPosition.y + topMargin;

    for (int index = 0; index < IM_ARRAYSIZE(counters); ++index)
    {
        const Counter& counter = counters[index];
        const ImVec2 boxMin(startX + (index * (boxWidth + boxSpacing)), topY);
        const ImVec2 boxMax(boxMin.x + boxWidth, boxMin.y + boxHeight);
        const std::string value = std::to_string(counter.count);
        const ImVec2 textSize = font->CalcTextSizeA(RadarCounterFontSize, FLT_MAX, 0.0f, value.c_str());
        const ImU32 textColour = ImColor(counter.colour.x, counter.colour.y, counter.colour.z, counter.colour.w);

        drawList->AddRectFilled(boxMin, boxMax, boxBackground, 3.0f);
        drawList->AddRect(boxMin, boxMax, boxBorder, 3.0f);
        drawList->AddText(font, RadarCounterFontSize, ImVec2(boxMin.x + ((boxWidth - textSize.x) * 0.5f), boxMin.y + ((boxHeight - textSize.y) * 0.5f)),
                          textColour, value.c_str());

        if (ImGui::IsMouseHoveringRect(boxMin, boxMax))
        {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(counter.tooltip);
            ImGui::EndTooltip();
        }
    }
}

void renderRosterMismatchWarning()
{
    const PlayerRosterStatus status = registeredPlayers.getRosterStatus();
    if (!status.possibleMissingEntities)
        return;

    ImFont* font = GetSelectedRadarFont();
    if (font == nullptr)
        font = ImGui::GetFont();

    const std::string text = "POSSIBLE MISSING ENTITIES  Registered: " + std::to_string(status.registeredCount) +
        " | Cached: " + std::to_string(status.cachedRegisteredCount);
    ImGuiViewport* viewport = ImGui::GetMainViewport();
    constexpr float fontSize = 15.0f;
    const ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text.c_str());
    const ImVec2 boxSize(textSize.x + 24.0f, textSize.y + 14.0f);
    const ImVec2 boxMin(viewport->WorkPos.x + (viewport->WorkSize.x - boxSize.x) * 0.5f, viewport->WorkPos.y + 8.0f);
    const ImVec2 boxMax(boxMin.x + boxSize.x, boxMin.y + boxSize.y);
    const ImVec2 textPosition(boxMin.x + 12.0f, boxMin.y + 7.0f);
    ImDrawList* drawList = ImGui::GetForegroundDrawList(viewport);

    drawList->AddRectFilled(boxMin, boxMax, IM_COL32(48, 32, 3, 238), 5.0f);
    drawList->AddRect(boxMin, boxMax, IM_COL32(255, 184, 46, 255), 5.0f, 0, 2.0f);
    drawList->AddText(font, fontSize, textPosition, IM_COL32(255, 220, 128, 255), text.c_str());
}
} // namespace

// select what window to not close on run
// settings,lootfilters,players,fuser
void closeSettingWindows(std::string dontClose)
{
    if (dontClose != "settings")
        appMenu::appSettings = false;
    if (dontClose != "lootfilters")
        appMenu::appLootFilters = false;
    if (dontClose != "quests")
        appMenu::appQuests = false;
    if (dontClose != "fuser")
        appMenu::appFuser = false;
    if (dontClose != "inputdevice")
        appMenu::appInputDevice = false;
    if (dontClose != "watchlist")
        appMenu::appWatchList = false;
}

boneListIndexes IndexToBoneList(int index)
{
    switch (index)
    {
    case 0:
        return boneListIndexes::Pelvis;
    case 1:
        return boneListIndexes::Head;
    case 2:
        return boneListIndexes::Neck;
    case 3:
        return boneListIndexes::Spine;
    case 4:
        return boneListIndexes::LForearm;
    case 5:
        return boneListIndexes::LPalm;
    case 6:
        return boneListIndexes::RForearm;
    case 7:
        return boneListIndexes::RPalm;
    case 8:
        return boneListIndexes::LThigh;
    case 9:
        return boneListIndexes::LFoot;
    case 10:
        return boneListIndexes::RThigh;
    case 11:
        return boneListIndexes::RFoot;
    }
}

bool showResSelectionBox()
{
    if (espGlobals::gameRes.x == 3840 && espGlobals::gameRes.y == 2160)
    {
        espGlobals::gameResInt = RES_3840X2160;
    }
    else if (espGlobals::gameRes.x == 3440 && espGlobals::gameRes.y == 1440)
    {
        espGlobals::gameResInt = RES_3440X1440;
    }
    else if (espGlobals::gameRes.x == 2560 && espGlobals::gameRes.y == 1440)
    {
        espGlobals::gameResInt = RES_1440P;
    }
    else
    {
        espGlobals::gameResInt = RES_1080P;
    }

    // Resolution options
    const char* resolutionOptions[] = {"1920x1080", "2560x1440", "3440x1440", "3840x2160"};

    const float rowStartX = ImGui::GetCursorPosX();
    const float controlX = menuLayout::ControlColumnX(rowStartX, ImGui::GetContentRegionAvail().x);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("PC Resolution (Game)");
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), controlX));
    ImGui::SetNextItemWidth(std::clamp(ImGui::GetContentRegionAvail().x, 120.0f, 220.0f));

    if (ImGui::Combo("##gameResolution", &espGlobals::gameResInt, resolutionOptions, IM_ARRAYSIZE(resolutionOptions)))
    {
        // Update resolution based on selection
        switch (espGlobals::gameResInt)
        {
        case RES_1080P:
            espGlobals::gameRes = {1920, 1080};
            break;

        case RES_1440P:
            espGlobals::gameRes = {2560, 1440};
            break;

        case RES_3440X1440:
            espGlobals::gameRes = {3440, 1440};
            break;

        case RES_3840X2160:
            espGlobals::gameRes = {3840, 2160};
            break;

        default:
            espGlobals::gameResInt = RES_1080P;
            espGlobals::gameRes = {1920, 1080};
            break;
        }
        return true;
    }
    return false;
}

bool LoadTextureFromFile(const char* filename, PDIRECT3DTEXTURE9* out_texture, int* out_width, int* out_height)
{
    // Load texture from disk
    PDIRECT3DTEXTURE9 texture;
    HRESULT hr = D3DXCreateTextureFromFile(g_pd3dDevice, filename, &texture);
    if (hr != S_OK)
        return false;

    // Retrieve description of the texture surface so we can access its size
    D3DSURFACE_DESC my_image_desc;
    texture->GetLevelDesc(0, &my_image_desc);
    *out_texture = texture;
    *out_width = (int)my_image_desc.Width;
    *out_height = (int)my_image_desc.Height;
    return true;
}

namespace
{
constexpr double HolidaySleighCycleSeconds = 180.0;
constexpr double HolidaySleighTravelSeconds = 28.0;
constexpr double HolidaySleighFrameSeconds = 0.13;
constexpr float HolidaySleighSourceWidth = 1086.0f;
constexpr float HolidaySleighSourceHeight = 241.0f;
constexpr size_t WaitingSnowflakeCount = 150;
constexpr std::array<int, 6> HolidaySleighResourceIds = {IDR_HOLIDAY_SLEIGH_FRAME_0, IDR_HOLIDAY_SLEIGH_FRAME_1, IDR_HOLIDAY_SLEIGH_FRAME_2,
                                                         IDR_HOLIDAY_SLEIGH_FRAME_3, IDR_HOLIDAY_SLEIGH_FRAME_4, IDR_HOLIDAY_SLEIGH_FRAME_5};

std::array<PDIRECT3DTEXTURE9, HolidaySleighResourceIds.size()> holidaySleighFrames{};

struct WaitingSnowflake
{
    float x = 0.0f;
    float y = 0.0f;
    float speed = 0.0f;
    float drift = 0.0f;
    float radius = 0.0f;
    float phase = 0.0f;
    ImU8 alpha = 0;
};

float SnowRandom(std::uint32_t& state)
{
    state = state * 1664525u + 1013904223u;
    return static_cast<float>((state >> 8) & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

void RenderWaitingSnow(bool active)
{
    static std::array<WaitingSnowflake, WaitingSnowflakeCount> snowflakes{};
    static bool initialized = false;
    static float elapsed = 0.0f;

    if (!active)
    {
        initialized = false;
        elapsed = 0.0f;
        return;
    }

    const ImVec2 windowPosition = ImGui::GetWindowPos();
    const ImVec2 windowSize = ImGui::GetWindowSize();
    if (windowSize.x <= 1.0f || windowSize.y <= 1.0f)
        return;

    if (!initialized)
    {
        std::uint32_t randomState = 0x534E4F57u;
        for (WaitingSnowflake& snowflake : snowflakes)
        {
            snowflake.x = SnowRandom(randomState) * windowSize.x;
            snowflake.y = SnowRandom(randomState) * windowSize.y;
            snowflake.speed = 22.0f + SnowRandom(randomState) * 42.0f;
            snowflake.drift = 5.0f + SnowRandom(randomState) * 13.0f;
            snowflake.radius = 0.8f + SnowRandom(randomState) * 1.9f;
            snowflake.phase = SnowRandom(randomState) * 6.2831853f;
            snowflake.alpha = static_cast<ImU8>(90.0f + SnowRandom(randomState) * 125.0f);
        }
        initialized = true;
    }

    const float deltaTime = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.05f);
    elapsed += deltaTime;
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    drawList->PushClipRect(windowPosition, ImVec2(windowPosition.x + windowSize.x, windowPosition.y + windowSize.y), true);

    const float snowbankDepth = std::clamp(44.0f * globals::appTextScale, 38.0f, 66.0f);
    const float snowbankTop = windowPosition.y + windowSize.y - snowbankDepth;
    const ImU32 snowbankColour = IM_COL32(245, 249, 255, 255);
    drawList->AddRectFilled(
        ImVec2(windowPosition.x, snowbankTop),
        ImVec2(windowPosition.x + windowSize.x, windowPosition.y + windowSize.y),
        snowbankColour);

    for (int moundIndex = 0, x = -28; static_cast<float>(x) < windowSize.x + 50.0f; ++moundIndex, x += 42)
    {
        const float radius = 28.0f + static_cast<float>((moundIndex * 17) % 18);
        const float centreY = snowbankTop + radius * (0.36f + static_cast<float>((moundIndex * 7) % 5) * 0.025f);
        drawList->AddCircleFilled(
            ImVec2(windowPosition.x + static_cast<float>(x), centreY),
            radius,
            snowbankColour,
            18);
    }

    for (size_t index = 0; index < snowflakes.size(); ++index)
    {
        WaitingSnowflake& snowflake = snowflakes[index];
        snowflake.y += snowflake.speed * deltaTime;
        snowflake.x += std::sin(elapsed * 0.7f + snowflake.phase) * snowflake.drift * deltaTime;

        if (snowflake.y > windowSize.y + snowflake.radius)
        {
            std::uint32_t randomState = static_cast<std::uint32_t>(index * 2654435761u) ^ static_cast<std::uint32_t>(elapsed * 1000.0f);
            snowflake.x = SnowRandom(randomState) * windowSize.x;
            snowflake.y = -snowflake.radius;
        }
        if (snowflake.x < -snowflake.radius)
            snowflake.x = windowSize.x + snowflake.radius;
        else if (snowflake.x > windowSize.x + snowflake.radius)
            snowflake.x = -snowflake.radius;

        drawList->AddCircleFilled(
            ImVec2(windowPosition.x + snowflake.x, windowPosition.y + snowflake.y),
            snowflake.radius,
            IM_COL32(245, 249, 255, snowflake.alpha),
            8);
    }

    drawList->PopClipRect();
}

void ReleaseHolidaySleighAnimation()
{
    for (PDIRECT3DTEXTURE9& texture : holidaySleighFrames)
    {
        if (texture != nullptr)
        {
            texture->Release();
            texture = nullptr;
        }
    }
}

bool LoadHolidaySleighAnimation()
{
    ReleaseHolidaySleighAnimation();
    HMODULE module = GetModuleHandleW(nullptr);

    for (size_t frameIndex = 0; frameIndex < HolidaySleighResourceIds.size(); ++frameIndex)
    {
        HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(HolidaySleighResourceIds[frameIndex]), MAKEINTRESOURCEW(10));
        if (resource == nullptr)
        {
            ReleaseHolidaySleighAnimation();
            return false;
        }

        HGLOBAL loadedResource = LoadResource(module, resource);
        const void* data = loadedResource != nullptr ? LockResource(loadedResource) : nullptr;
        const DWORD dataSize = SizeofResource(module, resource);
        if (data == nullptr || dataSize == 0 || FAILED(D3DXCreateTextureFromFileInMemory(g_pd3dDevice, data, dataSize, &holidaySleighFrames[frameIndex])))
        {
            ReleaseHolidaySleighAnimation();
            return false;
        }
    }

    return true;
}

void RenderHolidaySleigh()
{
    if (holidaySleighFrames.front() == nullptr)
        return;

    static const auto animationStarted = std::chrono::steady_clock::now();
    const double elapsedSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - animationStarted).count();
    const double cycleElapsed = std::fmod(elapsedSeconds, HolidaySleighCycleSeconds);
    if (cycleElapsed >= HolidaySleighTravelSeconds)
        return;

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float imageHeight = std::clamp(57.2f * globals::appTextScale, 46.8f, 85.8f);
    const float imageWidth = imageHeight * (HolidaySleighSourceWidth / HolidaySleighSourceHeight);
    const float travelProgress = static_cast<float>(cycleElapsed / HolidaySleighTravelSeconds);
    const float imageX = viewport->WorkPos.x - imageWidth + travelProgress * (viewport->WorkSize.x + imageWidth);
    const float imageY = viewport->WorkPos.y + viewport->WorkSize.y - imageHeight;
    const double animationDuration = HolidaySleighFrameSeconds * static_cast<double>(holidaySleighFrames.size());
    const size_t frameIndex = std::min(static_cast<size_t>(std::fmod(cycleElapsed, animationDuration) / HolidaySleighFrameSeconds), holidaySleighFrames.size() - 1);
    ImDrawList* drawList = ImGui::GetForegroundDrawList(viewport);

    drawList->PushClipRect(viewport->WorkPos, ImVec2(viewport->WorkPos.x + viewport->WorkSize.x, viewport->WorkPos.y + viewport->WorkSize.y), true);
    drawList->AddImage(holidaySleighFrames[frameIndex], ImVec2(imageX, imageY), ImVec2(imageX + imageWidth, imageY + imageHeight));
    drawList->PopClipRect();
}
} // namespace

static glm::vec4* GetMarkerEditorColour(MarkerCategory category, int playerType)
{
    if (category == MarkerCategory::Player)
    {
        glm::vec4* playerColours[] = {
            &coloursGlobals::playerPMC,
            &coloursGlobals::playerScav,
            &coloursGlobals::playerAI,
            &coloursGlobals::playerBoss,
            &coloursGlobals::playerBlackDiv,
            &coloursGlobals::playerLocal,
            &coloursGlobals::playerFriendly,
            &coloursGlobals::playerWatched,
            &coloursGlobals::aiBTR
        };
        return playerColours[std::clamp(playerType, 0, IM_ARRAYSIZE(playerColours) - 1)];
    }

    switch (category)
    {
    case MarkerCategory::Loot: return &coloursGlobals::valueLootColour;
    case MarkerCategory::Quest: return &coloursGlobals::questMarker;
    case MarkerCategory::Exfil: return &coloursGlobals::exfils;
    case MarkerCategory::Grenade: return &coloursGlobals::grenades;
    case MarkerCategory::Tripwire: return &coloursGlobals::tripwires;
    case MarkerCategory::Corpse: return &coloursGlobals::playerCorpse;
    case MarkerCategory::Container: return &coloursGlobals::containerColour;
    case MarkerCategory::GroupLine: return &coloursGlobals::playerGroupLine;
    case MarkerCategory::Crosshair: return &coloursGlobals::crosshair;
    case MarkerCategory::FovCircle: return &coloursGlobals::fovCircle;
    default: return &coloursGlobals::playerPMC;
    }
}

static glm::vec4 GetMarkerEditorExfilColour(int status, MarkerView view)
{
    switch (status)
    {
    case 1: return view == MarkerView::Radar ? glm::vec4(0.0f, 1.0f, 0.0f, 1.0f) : glm::vec4(0.2f, 1.0f, 0.2f, 1.0f);
    case 2: return view == MarkerView::Radar ? glm::vec4(1.0f, 0.0f, 0.0f, 1.0f) : glm::vec4(1.0f, 0.2f, 0.2f, 1.0f);
    case 3: return view == MarkerView::Radar ? glm::vec4(1.0f, 0.5f, 0.0f, 1.0f) : glm::vec4(1.0f, 0.65f, 0.0f, 1.0f);
    case 4: return glm::vec4(0.85f, 0.35f, 1.0f, 1.0f);
    case 5: return glm::vec4(0.2f, 0.8f, 1.0f, 1.0f);
    default: return coloursGlobals::exfils;
    }
}

static void DrawMarkerEditorPreviewShape(ImDrawList* drawList, const ImVec2& centre, const MarkerViewStyle& view, const MarkerStyle& style, const glm::vec4& colour)
{
    DrawRadarMarkerShape(drawList, centre, -IM_PI * 0.5f, style, view.shape, view.size, colour);
}

static void DrawMarkerEditorCrosshairPreview(ImDrawList* drawList, const ImVec2& centre, const MarkerViewStyle& view, const MarkerStyle& style,
    const glm::vec4& colour)
{
    DrawCrosshairShape(drawList, centre, view, style, colour);
}

static void DrawMarkerEditorPreviewText(ImDrawList* drawList, const ImVec2& position, const MarkerViewStyle& view, const MarkerStyle& style,
    const glm::vec4& markerColour, const char* text, bool centered = true)
{
    if (!text || text[0] == '\0')
        return;

    const glm::vec4 textColour = GetMarkerTextColour(style, markerColour);
    const ImU32 drawColour = ImGui::ColorConvertFloat4ToU32(ImVec4(textColour.r, textColour.g, textColour.b, textColour.a));
    const ImU32 effectColour = ImGui::ColorConvertFloat4ToU32(ImVec4(style.textOutlineColour.r, style.textOutlineColour.g,
        style.textOutlineColour.b, style.textOutlineColour.a * markerColour.a));
    ImVec2 drawPosition = position;
    if (centered)
        drawPosition.x -= ImGui::GetFont()->CalcTextSizeA(view.fontSize, FLT_MAX, 0.0f, text).x * 0.5f;

    if (style.textShadow)
        drawList->AddText(ImGui::GetFont(), view.fontSize, ImVec2(drawPosition.x + style.shadowOffset, drawPosition.y + style.shadowOffset), effectColour, text);
    if (style.textOutline)
    {
        drawList->AddText(ImGui::GetFont(), view.fontSize, ImVec2(drawPosition.x - 1.0f, drawPosition.y), effectColour, text);
        drawList->AddText(ImGui::GetFont(), view.fontSize, ImVec2(drawPosition.x + 1.0f, drawPosition.y), effectColour, text);
        drawList->AddText(ImGui::GetFont(), view.fontSize, ImVec2(drawPosition.x, drawPosition.y - 1.0f), effectColour, text);
        drawList->AddText(ImGui::GetFont(), view.fontSize, ImVec2(drawPosition.x, drawPosition.y + 1.0f), effectColour, text);
    }
    drawList->AddText(ImGui::GetFont(), view.fontSize, drawPosition, drawColour, text);
}

static void DrawMarkerEditorPreviewBackground(ImDrawList* drawList, const ImVec2& minimum, const ImVec2& maximum, MarkerView viewMode)
{
    drawList->PushClipRect(minimum, maximum, true);
    if (viewMode == MarkerView::Radar)
    {
        drawList->AddRectFilled(minimum, maximum, IM_COL32(27, 34, 31, 255));
        for (float x = minimum.x; x < maximum.x; x += 24.0f)
            drawList->AddLine(ImVec2(x, minimum.y), ImVec2(x, maximum.y), IM_COL32(83, 101, 91, 42));
        for (float y = minimum.y; y < maximum.y; y += 24.0f)
            drawList->AddLine(ImVec2(minimum.x, y), ImVec2(maximum.x, y), IM_COL32(83, 101, 91, 42));
        drawList->AddLine(ImVec2(minimum.x - 12.0f, maximum.y - 42.0f), ImVec2(maximum.x + 18.0f, minimum.y + 35.0f), IM_COL32(99, 105, 99, 125), 11.0f);
        drawList->AddLine(ImVec2(minimum.x - 12.0f, maximum.y - 42.0f), ImVec2(maximum.x + 18.0f, minimum.y + 35.0f), IM_COL32(48, 55, 52, 255), 7.0f);
        drawList->AddRectFilled(ImVec2(minimum.x + 18.0f, minimum.y + 20.0f), ImVec2(minimum.x + 82.0f, minimum.y + 60.0f), IM_COL32(49, 59, 55, 255));
        drawList->AddRect(ImVec2(minimum.x + 18.0f, minimum.y + 20.0f), ImVec2(minimum.x + 82.0f, minimum.y + 60.0f), IM_COL32(108, 121, 114, 135));
    }
    else
    {
        const float horizon = minimum.y + (maximum.y - minimum.y) * 0.52f;
        drawList->AddRectFilled(minimum, ImVec2(maximum.x, horizon), IM_COL32(47, 58, 67, 255));
        drawList->AddRectFilled(ImVec2(minimum.x, horizon), maximum, IM_COL32(30, 35, 31, 255));
        drawList->AddCircleFilled(ImVec2(maximum.x - 38.0f, minimum.y + 34.0f), 17.0f, IM_COL32(224, 190, 122, 48), 24);
        drawList->AddRectFilled(ImVec2(minimum.x + 12.0f, horizon - 34.0f), ImVec2(minimum.x + 78.0f, horizon), IM_COL32(24, 29, 32, 255));
        drawList->AddRectFilled(ImVec2(maximum.x - 92.0f, horizon - 50.0f), ImVec2(maximum.x - 20.0f, horizon), IM_COL32(24, 29, 32, 255));
        for (int index = 0; index < 5; ++index)
        {
            const float y = horizon + 18.0f + static_cast<float>(index) * 22.0f;
            drawList->AddLine(ImVec2(minimum.x, y), ImVec2(maximum.x, y), IM_COL32(93, 101, 92, 28));
        }
    }
    drawList->PopClipRect();
}

static void DrawMarkerEditorPlayerPreview(ImDrawList* drawList, const ImVec2& centre, MarkerView viewMode, const MarkerViewStyle& view,
    const MarkerStyle& style, const glm::vec4& colour, int playerType)
{
    const ImU32 playerColour = ImGui::ColorConvertFloat4ToU32(ImVec4(colour.r, colour.g, colour.b, colour.a));
    const ImU32 referenceColour = IM_COL32(190, 198, 202, 48);
    if (playerType == static_cast<int>(PlayerMarkerType::Btr) && viewMode == MarkerView::Fuser)
    {
        for (int index = 0; index < 3; ++index)
        {
            const ImVec2 passenger(centre.x - 8.0f + static_cast<float>(index) * 8.0f, centre.y);
            drawList->AddCircleFilled(passenger, 3.5f, IM_COL32(0, 0, 0, 245), 12);
            drawList->AddCircleFilled(passenger, 2.4f, playerColour, 12);
        }
        DrawMarkerEditorPreviewText(drawList, ImVec2(centre.x, centre.y - 28.0f), view, style, colour, "BTR");
        return;
    }

    if (viewMode == MarkerView::Radar)
    {
        const int configuredAimLine = playerType == 5
            ? radarGlobals::localAimLine
            : (playerType == 6 ? radarGlobals::friendAimLine : radarGlobals::enemyAimLine);
        if (configuredAimLine > 0 && playerType != static_cast<int>(PlayerMarkerType::Btr))
        {
            const float previewLength = std::clamp(static_cast<float>(configuredAimLine) * 0.35f, 18.0f, 78.0f);
            drawList->AddLine(centre, ImVec2(centre.x, centre.y - previewLength), playerColour, 2.0f);
        }
        DrawMarkerEditorPreviewShape(drawList, centre, view, style, colour);
        DrawMarkerEditorPreviewText(drawList, ImVec2(centre.x, centre.y + view.size + 8.0f), view, style, colour,
            PlayerMarkerTypeName(static_cast<PlayerMarkerType>(playerType)));
        return;
    }

    const float headY = centre.y - 65.0f;
    const float pelvisY = centre.y + 18.0f;
    const ImVec2 head(centre.x, headY);
    const ImVec2 neck(centre.x, headY + 17.0f);
    const ImVec2 pelvis(centre.x, pelvisY);
    const ImVec2 leftHand(centre.x - 30.0f, centre.y - 7.0f);
    const ImVec2 rightHand(centre.x + 30.0f, centre.y - 7.0f);
    const ImVec2 leftFoot(centre.x - 17.0f, centre.y + 68.0f);
    const ImVec2 rightFoot(centre.x + 17.0f, centre.y + 68.0f);

    drawList->AddCircle(head, 9.0f, referenceColour, 18, 1.0f);
    drawList->AddLine(neck, pelvis, referenceColour, 1.0f);
    drawList->AddLine(neck, leftHand, referenceColour, 1.0f);
    drawList->AddLine(neck, rightHand, referenceColour, 1.0f);
    drawList->AddLine(pelvis, leftFoot, referenceColour, 1.0f);
    drawList->AddLine(pelvis, rightFoot, referenceColour, 1.0f);

    if (espGlobals::drawSkeletons)
    {
        drawList->AddCircle(head, 9.0f, playerColour, 18, 1.5f);
        drawList->AddLine(neck, pelvis, playerColour, 1.5f);
        drawList->AddLine(neck, leftHand, playerColour, 1.5f);
        drawList->AddLine(neck, rightHand, playerColour, 1.5f);
        drawList->AddLine(pelvis, leftFoot, playerColour, 1.5f);
        drawList->AddLine(pelvis, rightFoot, playerColour, 1.5f);
    }

    const ImVec2 boxMin(centre.x - 38.0f, headY - 12.0f);
    const ImVec2 boxMax(centre.x + 38.0f, centre.y + 72.0f);
    if (espGlobals::drawBoxPlayers)
    {
        constexpr float corner = 15.0f;
        drawList->AddLine(boxMin, ImVec2(boxMin.x + corner, boxMin.y), playerColour, 1.5f);
        drawList->AddLine(boxMin, ImVec2(boxMin.x, boxMin.y + corner), playerColour, 1.5f);
        drawList->AddLine(ImVec2(boxMax.x, boxMin.y), ImVec2(boxMax.x - corner, boxMin.y), playerColour, 1.5f);
        drawList->AddLine(ImVec2(boxMax.x, boxMin.y), ImVec2(boxMax.x, boxMin.y + corner), playerColour, 1.5f);
        drawList->AddLine(ImVec2(boxMin.x, boxMax.y), ImVec2(boxMin.x + corner, boxMax.y), playerColour, 1.5f);
        drawList->AddLine(ImVec2(boxMin.x, boxMax.y), ImVec2(boxMin.x, boxMax.y - corner), playerColour, 1.5f);
        drawList->AddLine(boxMax, ImVec2(boxMax.x - corner, boxMax.y), playerColour, 1.5f);
        drawList->AddLine(boxMax, ImVec2(boxMax.x, boxMax.y - corner), playerColour, 1.5f);
    }
    if (espGlobals::drawHeadDot)
        drawList->AddCircleFilled(ImVec2(head.x, head.y - 2.0f), (std::max)(2.0f, espGlobals::headDotSize), playerColour, 16);
    if (espGlobals::drawHealthPlayers)
    {
        drawList->AddRectFilled(ImVec2(boxMin.x - 8.0f, boxMin.y), ImVec2(boxMin.x - 4.0f, boxMax.y), IM_COL32(0, 0, 0, 210));
        drawList->AddRectFilled(ImVec2(boxMin.x - 7.0f, boxMin.y + 18.0f), ImVec2(boxMin.x - 5.0f, boxMax.y - 1.0f), IM_COL32(47, 224, 83, 255));
    }
    const std::string playerLabel = std::string(PlayerMarkerTypeName(static_cast<PlayerMarkerType>(playerType))) + " [84m]";
    DrawMarkerEditorPreviewText(drawList, ImVec2(centre.x, boxMax.y + 7.0f), view, style, colour, playerLabel.c_str());
}

static void RenderMarkerEditorPanel()
{
    static AppearanceConfig draft = appearanceManager.GetConfig();
    static MarkerCategory category = MarkerCategory::Player;
    static MarkerView viewMode = MarkerView::Radar;
    static int playerType = 0;
    static int exfilPreviewStatus = 1;

    if (category == MarkerCategory::GroupLine)
        category = MarkerCategory::Player;

    if (ImGui::BeginTabBar("##markerTypes", ImGuiTabBarFlags_FittingPolicyScroll))
    {
        for (int index = 0; index < static_cast<int>(MarkerCategory::Count); ++index)
        {
            const MarkerCategory candidate = static_cast<MarkerCategory>(index);
            if (candidate == MarkerCategory::GroupLine)
                continue;
            if (ImGui::BeginTabItem(MarkerCategoryName(candidate)))
            {
                category = candidate;
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }

    MarkerStyle& style = draft.markers[static_cast<size_t>(category)];
    bool changed = false;
    const float previewWidth = 300.0f;
    constexpr float panelHeight = 435.0f;
    ImGui::BeginChild("##markerControls", ImVec2(ImGui::GetContentRegionAvail().x - previewWidth - 10.0f, panelHeight), false);
    const float rowStartX = ImGui::GetCursorPosX();
    const float controlX = rowStartX + 142.0f;
    constexpr float controlWidth = 170.0f;
    const auto beginRow = [&](const char* label)
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine();
        ImGui::SetCursorPosX(controlX);
    };
    const auto colourButton = [&](const char* id, glm::vec4* colour)
    {
        ImGui::PushID(id);
        const bool colourChanged = ImGui::ColorEdit4("##colour", &colour->x,
            ImGuiColorEditFlags_Float | ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_AlphaBar | ImGuiColorEditFlags_AlphaPreviewHalf);
        ImGui::PopID();
        return colourChanged;
    };

    ImGui::TextDisabled("VIEW");
    if (category == MarkerCategory::Crosshair || category == MarkerCategory::FovCircle)
    {
        viewMode = MarkerView::Fuser;
        ImGui::TextUnformatted("Fuser only");
    }
    else
    {
        if (ImGui::RadioButton("Radar", viewMode == MarkerView::Radar))
            viewMode = MarkerView::Radar;
        ImGui::SameLine();
        if (ImGui::RadioButton("Fuser", viewMode == MarkerView::Fuser))
            viewMode = MarkerView::Fuser;
    }

    ImGui::Spacing();
    glm::vec4 exfilPreviewColour = GetMarkerEditorExfilColour(exfilPreviewStatus, viewMode);
    glm::vec4* markerColour = GetMarkerEditorColour(category, playerType);
    if (category == MarkerCategory::Player)
    {
        static constexpr const char* PlayerTypes[] = {"PMC", "Player scav", "AI", "Boss", "Black Division", "Local player", "Friendly", "Watched", "BTR"};
        beginRow("Player type");
        ImGui::SetNextItemWidth(105.0f);
        ImGui::Combo("##playerType", &playerType, PlayerTypes, IM_ARRAYSIZE(PlayerTypes));
        markerColour = GetMarkerEditorColour(category, playerType);
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::TextDisabled("Colour");
        ImGui::SameLine(0.0f, 6.0f);
        changed |= colourButton("playerColour", markerColour);
    }
    else if (category == MarkerCategory::Exfil)
    {
        static constexpr const char* ExfilStatuses[] = {"Default", "Open", "Closed", "Pending / required", "Secret", "Transit"};
        beginRow("Preview status");
        ImGui::SetNextItemWidth(120.0f);
        ImGui::Combo("##exfilStatus", &exfilPreviewStatus, ExfilStatuses, IM_ARRAYSIZE(ExfilStatuses));
        exfilPreviewColour = GetMarkerEditorExfilColour(exfilPreviewStatus, viewMode);
        markerColour = &exfilPreviewColour;
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::TextDisabled("Status colour");
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::ColorButton("##exfilStatusColour", ImVec4(markerColour->r, markerColour->g, markerColour->b, markerColour->a),
            ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_AlphaPreviewHalf);
    }
    else
    {
        beginRow("Colour");
        changed |= colourButton("markerColour", markerColour);
    }

    MarkerViewStyle& baseView = GetMarkerViewStyle(style, viewMode);
    PlayerMarkerStyle* playerMarker = category == MarkerCategory::Player
        ? &draft.playerMarkers[static_cast<size_t>(std::clamp(playerType, 0, static_cast<int>(PlayerMarkerType::Count) - 1))]
        : nullptr;
    MarkerViewStyle view = baseView;
    if (playerMarker && viewMode == MarkerView::Radar)
    {
        view.shape = playerMarker->shape;
        view.size = playerMarker->size;
    }
    const bool playerFuser = category == MarkerCategory::Player && viewMode == MarkerView::Fuser;
    const bool specializedMarker = playerFuser || category == MarkerCategory::Grenade || category == MarkerCategory::Tripwire ||
        category == MarkerCategory::GroupLine || category == MarkerCategory::FovCircle;
    ImGui::SeparatorText(playerFuser ? "Player ESP" : (category == MarkerCategory::Crosshair ? "Crosshair" : "Marker"));
    if (!specializedMarker)
    {
        static constexpr MarkerShape StandardShapes[] = {MarkerShape::Circle, MarkerShape::Square, MarkerShape::Triangle, MarkerShape::Diamond, MarkerShape::Cross, MarkerShape::X};
        static constexpr MarkerShape BtrShapes[] = {MarkerShape::Circle, MarkerShape::Square, MarkerShape::Triangle, MarkerShape::Diamond, MarkerShape::Cross, MarkerShape::X, MarkerShape::Tank};
        static constexpr MarkerShape CorpseShapes[] = {MarkerShape::Circle, MarkerShape::Square, MarkerShape::Triangle, MarkerShape::Diamond, MarkerShape::Cross, MarkerShape::X, MarkerShape::SkullCrossbones};
        const bool btrMarker = playerMarker && playerType == static_cast<int>(PlayerMarkerType::Btr);
        const MarkerShape* availableShapes = category == MarkerCategory::Corpse ? CorpseShapes : (btrMarker ? BtrShapes : StandardShapes);
        const int availableShapeCount = category == MarkerCategory::Corpse ? IM_ARRAYSIZE(CorpseShapes) : (btrMarker ? IM_ARRAYSIZE(BtrShapes) : IM_ARRAYSIZE(StandardShapes));
        beginRow("Shape");
        ImGui::SetNextItemWidth(controlWidth);
        if (ImGui::BeginCombo("##shape", MarkerShapeName(view.shape)))
        {
            for (int index = 0; index < availableShapeCount; ++index)
            {
                const MarkerShape candidate = availableShapes[index];
                const bool selected = view.shape == candidate;
                if (ImGui::Selectable(MarkerShapeName(candidate), selected))
                {
                    if (playerMarker)
                        playerMarker->shape = candidate;
                    else
                        baseView.shape = candidate;
                    changed = true;
                }
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        beginRow("Size");
        ImGui::SetNextItemWidth(controlWidth);
        changed |= ImGui::SliderFloat("##size", playerMarker ? &playerMarker->size : &baseView.size, 3.0f, 30.0f, "%.1f px");
        if (category != MarkerCategory::Crosshair)
        {
            beginRow("Fill opacity");
            ImGui::SetNextItemWidth(controlWidth);
            changed |= ImGui::SliderFloat("##fill", &style.fillOpacity, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        }
        if (category == MarkerCategory::Crosshair)
        {
            beginRow("Line thickness");
            ImGui::SetNextItemWidth(controlWidth);
            changed |= ImGui::SliderFloat("##outlineThickness", &style.markerOutlineThickness, 0.5f, 5.0f, "%.1f px");
        }
        else
        {
            beginRow("Marker outline");
            changed |= ImGui::Checkbox("##markerOutline", &style.markerOutline);
            if (style.markerOutline)
            {
                beginRow("Outline thickness");
                ImGui::SetNextItemWidth(controlWidth);
                changed |= ImGui::SliderFloat("##outlineThickness", &style.markerOutlineThickness, 0.5f, 5.0f, "%.1f px");
                beginRow("Outline colour");
                changed |= colourButton("outlineColour", &style.markerOutlineColour);
            }
        }
    }
    else if (playerFuser)
    {
        PlayerMarkerStyle& silhouetteStyle = draft.playerMarkers[static_cast<size_t>(std::clamp(playerType, 0, static_cast<int>(PlayerMarkerType::Count) - 1))];
        beginRow("Entity silhouette");
        changed |= ImGui::Checkbox("##entitySilhouette", &silhouetteStyle.entitySilhouette);
        if (silhouetteStyle.entitySilhouette)
        {
            beginRow("Model");
            ImGui::SetNextItemWidth(controlWidth);
            int model = static_cast<int>(silhouetteStyle.silhouetteModel);
            if (ImGui::Combo("##silhouetteModel", &model, "Classic\0Human\0"))
            {
                silhouetteStyle.silhouetteModel = static_cast<SilhouetteModel>(model);
                changed = true;
            }
            beginRow("Fill opacity");
            ImGui::SetNextItemWidth(controlWidth);
            changed |= ImGui::SliderFloat("##silhouetteOpacity", &silhouetteStyle.silhouetteOpacity, 0.05f, 0.8f, "%.2f");
        }
        ImGui::TextWrapped("Classic uses the original rounded silhouette. Human adds shaped limbs, a fitted torso, hands and feet. Both follow projected bones; neither is a hitbox.");
    }
    else if (category == MarkerCategory::Tripwire)
    {
        ImGui::TextWrapped("Tripwires keep their anchor-to-endpoint line and compact armed endpoint.");
    }
    else if (category == MarkerCategory::GroupLine)
    {
        ImGui::TextWrapped("Player group connections remain lines between members.");
    }
    else if (category == MarkerCategory::FovCircle)
    {
        beginRow("Line thickness");
        ImGui::SetNextItemWidth(controlWidth);
        changed |= ImGui::SliderFloat("##fovThickness", &style.markerOutlineThickness, 0.5f, 5.0f, "%.1f px");
        ImGui::TextWrapped("Radius continues to follow the Aim FOV setting.");
    }
    else
    {
        ImGui::TextWrapped("Grenades keep their radar danger ring and fuser warning label.");
    }

    const bool hasLabel = category != MarkerCategory::Crosshair && category != MarkerCategory::FovCircle && category != MarkerCategory::GroupLine;
    if (hasLabel)
    {
        ImGui::SeparatorText("Label");
        if (category == MarkerCategory::Corpse)
        {
            beginRow("Show corpse text");
            changed |= ImGui::Checkbox("##showCorpseText", &baseView.showText);
        }
        if (category != MarkerCategory::Corpse || baseView.showText)
        {
            beginRow("Font size");
            ImGui::SetNextItemWidth(controlWidth);
            changed |= ImGui::SliderFloat("##fontSize", &baseView.fontSize, 8.0f, 32.0f, "%.0f px");
            beginRow("Use marker colour");
            changed |= ImGui::Checkbox("##useMarkerColour", &style.useMarkerColourForText);
            if (!style.useMarkerColourForText)
            {
                beginRow("Text colour");
                changed |= colourButton("textColour", &style.textColour);
            }
            beginRow("Text outline");
            changed |= ImGui::Checkbox("##textOutline", &style.textOutline);
            beginRow("Text shadow");
            changed |= ImGui::Checkbox("##textShadow", &style.textShadow);
            if (style.textOutline || style.textShadow)
            {
                beginRow("Effect colour");
                changed |= colourButton("effectColour", &style.textOutlineColour);
            }
            if (style.textShadow)
            {
                beginRow("Shadow offset");
                ImGui::SetNextItemWidth(controlWidth);
                changed |= ImGui::SliderFloat("##shadowOffset", &style.shadowOffset, 1.0f, 6.0f, "%.1f px");
            }
        }
    }

    ImGui::Spacing();
    ImGui::SetCursorPosX(controlX);
    if (ImGui::Button("Reset", ImVec2(controlWidth, 26.0f)))
    {
        if (playerMarker)
            appearanceManager.ResetPlayerMarkerStyle(draft, static_cast<PlayerMarkerType>(playerType));
        else
            appearanceManager.ResetStyle(draft, category);
        changed = true;
    }
    ImGui::EndChild();

    view = baseView;
    if (playerMarker)
    {
        view.shape = playerMarker->shape;
        view.size = playerMarker->size;
    }

    if (changed)
    {
        if (category == MarkerCategory::Crosshair)
        {
            espGlobals::crosshairSize = static_cast<int>(std::round(view.size));
            if (view.shape == MarkerShape::Circle || view.shape == MarkerShape::Cross)
                espGlobals::crosshairType = view.shape == MarkerShape::Cross ? 1 : 0;
        }
        appearanceManager.Apply(draft);
        configManager.SaveConfig();
    }

    ImGui::SameLine();
    ImGui::BeginChild("##markerPreviewPanel", ImVec2(0.0f, panelHeight), true);
    ImGui::TextDisabled("LIVE PREVIEW");
    ImGui::Text("%s  /  %s", MarkerCategoryName(category), viewMode == MarkerView::Radar ? "Radar" : "Fuser");
    const ImVec2 canvasMin = ImGui::GetCursorScreenPos();
    const ImVec2 canvasSize(ImGui::GetContentRegionAvail().x, 300.0f);
    const ImVec2 canvasMax(canvasMin.x + canvasSize.x, canvasMin.y + canvasSize.y);
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    DrawMarkerEditorPreviewBackground(drawList, canvasMin, canvasMax, viewMode);
    drawList->AddRect(canvasMin, canvasMax, IM_COL32(54, 62, 72, 255), 7.0f);

    const ImVec2 centre((canvasMin.x + canvasMax.x) * 0.5f, canvasMin.y + 132.0f);
    drawList->PushClipRect(canvasMin, canvasMax, true);
    if (category == MarkerCategory::Player)
    {
        DrawMarkerEditorPlayerPreview(drawList, centre, viewMode, view, style, *markerColour, playerType);
    }
    else if (category == MarkerCategory::Tripwire)
    {
        const ImU32 lineColour = ImGui::ColorConvertFloat4ToU32(ImVec4(markerColour->r, markerColour->g, markerColour->b, markerColour->a));
        const ImVec2 start(canvasMin.x + 35.0f, canvasMin.y + 80.0f);
        const ImVec2 end(canvasMax.x - 36.0f, canvasMax.y - 82.0f);
        drawList->AddLine(start, end, lineColour, 2.0f);
        drawList->AddCircleFilled(end, 4.0f, lineColour, 12);
        drawList->AddCircle(end, 5.0f, IM_COL32(0, 0, 0, 220), 12, 1.0f);
        if (viewMode == MarkerView::Fuser)
            DrawMarkerEditorPreviewText(drawList, ImVec2(end.x, end.y + 9.0f), view, style, *markerColour, "TRIPWIRE 18m");
    }
    else if (category == MarkerCategory::Grenade)
    {
        if (viewMode == MarkerView::Radar)
        {
            const ImU32 grenadeColour = ImGui::ColorConvertFloat4ToU32(ImVec4(markerColour->r, markerColour->g, markerColour->b, markerColour->a));
            drawList->AddCircleFilled(centre, 5.0f, grenadeColour, 18);
            drawList->AddCircle(centre, 15.0f, grenadeColour, 32, 1.0f);
        }
        else
        {
            DrawMarkerEditorPreviewText(drawList, centre, view, style, *markerColour, "NADE");
        }
    }
    else if (category == MarkerCategory::GroupLine)
    {
        const ImU32 lineColour = ImGui::ColorConvertFloat4ToU32(ImVec4(markerColour->r, markerColour->g, markerColour->b, markerColour->a));
        const ImVec2 start(canvasMin.x + 42.0f, canvasMax.y - 72.0f);
        const ImVec2 end(canvasMax.x - 42.0f, canvasMin.y + 72.0f);
        drawList->AddCircleFilled(start, 5.0f, lineColour, 16);
        drawList->AddCircleFilled(end, 5.0f, lineColour, 16);
        drawList->AddLine(start, end, lineColour, 2.0f);
    }
    else if (category == MarkerCategory::Crosshair)
    {
        DrawMarkerEditorCrosshairPreview(drawList, centre, view, style, *markerColour);
    }
    else if (category == MarkerCategory::FovCircle)
    {
        const ImU32 ringColour = ImGui::ColorConvertFloat4ToU32(ImVec4(markerColour->r, markerColour->g, markerColour->b, markerColour->a));
        drawList->AddCircle(centre, 68.0f, ringColour, 64, style.markerOutlineThickness);
    }
    else if (category == MarkerCategory::Exfil)
    {
        static constexpr const char* ExfilPreviewLabels[] = {"EXFIL", "EXFIL [Open]", "EXFIL [Closed]", "EXFIL [Pending]", "SECRET EXFIL", "TRANSIT"};
        DrawMarkerEditorPreviewShape(drawList, centre, view, style, *markerColour);
        DrawMarkerEditorPreviewText(drawList, ImVec2(centre.x, centre.y + view.size + 8.0f), view, style, *markerColour,
            ExfilPreviewLabels[std::clamp(exfilPreviewStatus, 0, IM_ARRAYSIZE(ExfilPreviewLabels) - 1)]);
    }
    else
    {
        DrawMarkerEditorPreviewShape(drawList, centre, view, style, *markerColour);
        if (category != MarkerCategory::Corpse || view.showText)
            DrawMarkerEditorPreviewText(drawList, ImVec2(centre.x, centre.y + view.size + 8.0f), view, style, *markerColour, MarkerCategoryName(category));
    }
    drawList->PopClipRect();
    ImGui::Dummy(canvasSize);

    ImGui::Spacing();
    ImGui::TextWrapped("Preview uses the real marker rules for the selected view. Radar and fuser label sizing remain independent.");
    ImGui::EndChild();
}

static void renderMenuSettings()
{
    enum class SettingsPage : int
    {
        App,
        Settings,
        Hideout,
        Appearance,
        Keybinds,
        Updates,
        Advanced
    };

    static SettingsPage activePage = SettingsPage::App;
    static char apiKeyBuffer[256]{};
    static bool apiKeyLoaded = false;
    static bool apiKeyChecked = false;
    static bool apiKeyValid = false;
    static std::string apiKeyStatus = "Not checked";
    static std::string apiKeyError;

    ImGuiViewport* viewport = ImGui::GetMainViewport();
    menuLayout::PrepareRightToolbarWindow(globals::settingsWindow, "Meaty Settings", ImVec2(900.0f, 720.0f), globals::appWindowAlpha);
    ImGui::SetNextWindowSize(ImVec2(900.0f, 720.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(720.0f, 500.0f), ImVec2(viewport->Size.x - 40.0f, viewport->Size.y - 40.0f));

    const ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoCollapse | menuLayout::WidgetMovementFlags(globals::settingsWindow);
    if (!ImGui::Begin("Meaty Settings", &appMenu::appSettings, windowFlags))
    {
        ImGui::End();
        return;
    }

    if (menuLayout::RenderWidgetTitleBarControls(globals::settingsWindow))
        configManager.SaveConfig();

    const auto saveIfChanged = [](bool changed)
    {
        if (changed)
            configManager.SaveConfig();
    };

    ImGui::BeginChild("##settingsNavigation", ImVec2(0.0f, 42.0f), false);

    const auto navigationItem = [&](const char* icon, const char* label, SettingsPage page)
    {
        if (menuLayout::TopTabButton(icon, label, activePage == page))
            activePage = page;
        ImGui::SameLine();
    };

    navigationItem(ICON_FA_DISPLAY, "App", SettingsPage::App);
    navigationItem(ICON_FA_GEARS, "Settings", SettingsPage::Settings);
    navigationItem(ICON_FA_DUMBBELL, "Hideout", SettingsPage::Hideout);
    navigationItem(ICON_FA_PALETTE, "Appearance", SettingsPage::Appearance);
    navigationItem(ICON_FA_KEY, "Keybinds", SettingsPage::Keybinds);
    navigationItem(ICON_FA_ARROWS_ROTATE, "Updates", SettingsPage::Updates);
    navigationItem(ICON_FA_SLIDERS, "Advanced", SettingsPage::Advanced);
    ImGui::EndChild();
    ImGui::BeginChild("##settingsContent", ImVec2(0.0f, 0.0f), false);
    menuLayout::PushContentInset();
    if (activePage == SettingsPage::App)
    {
        const bool dmaConnected = memoryGlobals::dmaConnected.load(std::memory_order_acquire);
        const bool processFound = memoryGlobals::processFound.load(std::memory_order_acquire);
        const bool working = mem.IsInitRunning();
        const bool stopping = mem.IsDisconnectRequested();

        if (menuLayout::BeginTwoColumns("##appColumns"))
        {
            menuLayout::NextColumn();
            if (menuLayout::Section("DMA Connection"))
            {
                if (working)
                {
                    ImGui::BeginDisabled();
                    ImGui::Button(stopping ? "Stopping..." : "Working...", ImVec2(130.0f, 28.0f));
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    if (!stopping && ImGui::Button("Disconnect", ImVec2(130.0f, 28.0f)))
                        mem.doDMADisconnect();
                }
                else if (!dmaConnected)
                {
                    if (ImGui::Button("Connect", ImVec2(130.0f, 28.0f)))
                        mem.doDMAConnect();
                }
                else
                {
                    if (ImGui::Button("Disconnect", ImVec2(130.0f, 28.0f)))
                        mem.doDMADisconnect();
                    ImGui::SameLine();
                    if (processFound && ImGui::Button("Soft restart", ImVec2(130.0f, 28.0f)))
                        registeredPlayers.softRestart();
                }

                if (!dmaConnected)
                {
                    saveIfChanged(menuLayout::ToggleRow("Connect automatically", "autoConnect", &memoryGlobals::dmaAutoConnect));
                    saveIfChanged(menuLayout::ToggleRow("Close connections", "closeConnections", &memoryGlobals::dmaCloseAll));
                }
                saveIfChanged(menuLayout::ToggleRow("Show connection stats", "showStats", &memoryGlobals::dmaShowStats));
            }

            if (menuLayout::Section("Application"))
            {
                saveIfChanged(menuLayout::SliderFloatRow("Window opacity", "windowAlpha", &globals::appWindowAlpha, 0.25f, 1.0f, "%.2f"));

                bool windowSettingsChanged = false;
                windowSettingsChanged |= menuLayout::ToggleRow("Maximize window", "maximizeWindow", &globals::appMaximizeWindow);
                windowSettingsChanged |= menuLayout::ToggleRow("Hide titlebar", "hideTitlebar", &globals::appHideTitlebar);
                if (windowSettingsChanged)
                {
                    ApplyRadarWindowSettings(static_cast<HWND>(viewport->PlatformHandleRaw));
                    configManager.SaveConfig();
                }

                saveIfChanged(menuLayout::ToggleRow("Use Meaty JSON mirror", "useMeatyJsonMirror", &globals::useMeatyJsonMirror));
                ImGui::TextWrapped(
                    "When disabled, item and task JSON is downloaded directly from Tarkov.dev. "
                    "The selected source is used the next time the local JSON cache needs refreshing.");
            }

            if (menuLayout::Section("WebRadar"))
            {
                if (webRadar.IsRunning())
                {
                    if (ImGui::Button("Stop WebRadar", ImVec2(150.0f, 28.0f)))
                        webRadar.Stop();
                    else
                    {
                        ImGui::SameLine();
                        if (ImGui::Button("WebRadar info", ImVec2(150.0f, 28.0f)))
                            ImGui::OpenPopup("WebRadar info");
                    }
                }
                else
                {
                    if (ImGui::Button("Start WebRadar", ImVec2(150.0f, 28.0f)))
                    {
                        if (webRadar.Start())
                            ImGui::OpenPopup("WebRadar info");
                    }
                    const std::string error = webRadar.LastError();
                    if (!error.empty())
                        ImGui::TextWrapped("%s", error.c_str());
                }

                bool privacyEnabled = webRadar.PrivacyEnabled();
                if (menuLayout::ToggleRow("Protect local/friend identities", "webRadarPrivacy", &privacyEnabled))
                    webRadar.SetPrivacyEnabled(privacyEnabled);
                ImGui::TextWrapped("When on, WebRadar hides local and friendly names and excludes their corpses from shared loot and the radar corpse list while sharing.");

                ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_Appearing);
                if (ImGui::BeginPopupModal("WebRadar info", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
                {
                    ImGui::TextUnformatted("Remote WebRadar link");
                    ImGui::Separator();
                    const std::string externalLink = webRadar.PublicSharePath();
                    if (!externalLink.empty())
                    {
                        ImGui::TextWrapped("%s", externalLink.c_str());
                        if (ImGui::Button("Copy external link", ImVec2(160.0f, 28.0f)))
                            ImGui::SetClipboardText(externalLink.c_str());
                    }
                    else
                        ImGui::TextWrapped("%s", webRadar.PublicIpStatus().c_str());
                    ImGui::Spacing();
                    ImGui::TextWrapped("Remote access requires port 8742 to reach this PC or an HTTPS tunnel. Direct HTTP exposes the access token in transit. Anyone with the link can view the live radar.");
                    if (ImGui::Button("Close", ImVec2(100.0f, 28.0f)))
                        ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
            }

            menuLayout::NextColumn();
            if (menuLayout::Section("Radar Window"))
            {
                saveIfChanged(menuLayout::SliderFloatRow("Radar max FPS", "radarMaxFps", &globals::appRadarMaxFPS, 15.0f, 240.0f, "%.0f FPS"));
                saveIfChanged(menuLayout::SliderFloatRow("Radar text scale", "radarText", &radarGlobals::textScale, 0.75f, 2.0f, "%.2fx"));
                saveIfChanged(menuLayout::SliderFloatRow("Radar marker scale", "radarMarkers", &radarGlobals::markerScale, 0.75f, 2.0f, "%.2fx"));
                saveIfChanged(menuLayout::ComboToggleRow("Radar font", "radarFont", &radarGlobals::fontIndex, RadarFontNames, IM_ARRAYSIZE(RadarFontNames), "Bold",
                                                          &radarGlobals::fontBold));
            }

            if (menuLayout::Section("Game Settings"))
            {
                if (showResSelectionBox())
                    configManager.SaveConfig();
            }
            menuLayout::EndTwoColumns();
        }

        if (menuLayout::Section("Dogtag Cloud API"))
        {
            ImGui::PushStyleColor(ImGuiCol_TextLink, ImVec4(0.30f, 0.68f, 1.00f, 1.00f));
            ImGui::TextLinkOpenURL("Get API access key from here", "https://apicloud.meatyradar.co.uk/");
            ImGui::PopStyleColor();

            if (!apiKeyLoaded)
            {
                strncpy_s(apiKeyBuffer, globals::dogTagAPIKey.c_str(), sizeof(apiKeyBuffer) - 1);
                apiKeyLoaded = true;
            }

            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("API key", apiKeyBuffer, IM_ARRAYSIZE(apiKeyBuffer), ImGuiInputTextFlags_Password);
            if (ImGui::Button("Save key", ImVec2(120.0f, 28.0f)))
            {
                globals::dogTagAPIKey = apiKeyBuffer;
                g_DogTagAPI.setApiKey(globals::dogTagAPIKey);
                configManager.SaveConfig();
                apiKeyChecked = false;
                apiKeyStatus = "Saved â€” not checked";
                apiKeyError.clear();
            }
            ImGui::SameLine();
            if (ImGui::Button("Check status", ImVec2(120.0f, 28.0f)))
            {
                g_DogTagAPI.setApiKey(apiKeyBuffer);
                apiKeyChecked = true;
                apiKeyValid = false;
                apiKeyStatus = "Checking...";
                apiKeyError.clear();
                const auto status = g_DogTagAPI.getKeyStatus();
                if (status && status->valid)
                {
                    apiKeyValid = true;
                    apiKeyStatus = "Active";
                }
                else
                {
                    apiKeyStatus = "Invalid, disabled or unavailable";
                    apiKeyError = status && !status->error.empty() ? status->error : "Could not verify the API key.";
                }
            }
            if (!globals::dogTagAPIKey.empty())
            {
                ImGui::SameLine();
                if (ImGui::Button("Clear", ImVec2(80.0f, 28.0f)))
                {
                    memset(apiKeyBuffer, 0, sizeof(apiKeyBuffer));
                    globals::dogTagAPIKey.clear();
                    g_DogTagAPI.clearApiKey();
                    configManager.SaveConfig();
                    apiKeyChecked = false;
                    apiKeyStatus = "No key set";
                    apiKeyError.clear();
                }
            }

            const ImVec4 statusColour = !apiKeyChecked ? ImVec4(1.0f, 0.75f, 0.2f, 1.0f)
                                        : apiKeyValid  ? ImVec4(0.2f, 1.0f, 0.35f, 1.0f)
                                                       : ImVec4(1.0f, 0.25f, 0.25f, 1.0f);
            ImGui::TextColored(statusColour, "Status: %s", apiKeyStatus.c_str());
            if (!apiKeyError.empty())
                ImGui::TextColored(ImVec4(1.0f, 0.25f, 0.25f, 1.0f), "%s", apiKeyError.c_str());
        }
    }
    else if (activePage == SettingsPage::Updates)
    {
        auto& offsetService = EftOffsetService::Instance();
        auto& unityOffsetService = UnityOffsetService::Instance();
        const bool eftResolving = offsetService.IsResolving();
        const bool unityResolving = unityOffsetService.IsResolving();
        const bool resolving = eftResolving || unityResolving;
        const bool dmaConnected = memoryGlobals::dmaConnected.load(std::memory_order_acquire);
        const bool dmaWorking = mem.IsInitRunning();
        const bool dmaOperational = mem.IsDmaOperational();

        if (menuLayout::Section("Full offset scan"))
        {
            ImGui::BeginDisabled(resolving || !dmaOperational || dmaWorking);
            if (ImGui::Button("Resolve all offsets", ImVec2(200.0f, 30.0f)))
                ImGui::OpenPopup("Resolve all offsets?");
            ImGui::EndDisabled();

            if (offsetService.HasResolveLog())
            {
                ImGui::SameLine();
                if (ImGui::Button("View resolve log", ImVec2(160.0f, 30.0f)))
                    ImGui::OpenPopup("Full offset scan log");
            }

            if (resolving)
                ImGui::TextUnformatted("Running full offset scan...");
            else if (!dmaOperational || dmaWorking)
                ImGui::TextDisabled(dmaConnected ? "Wait for the target process" : "Connect DMA first");

            ImGui::SetNextWindowSize(ImVec2(540.0f, 0.0f), ImGuiCond_Appearing);
            if (ImGui::BeginPopupModal("Resolve all offsets?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            {
                ImGui::TextWrapped(
                    "Make sure DMA is connected and EscapeFromTarkov.exe is in a fully loaded active raid. Meaty will use the existing shared DMA session "
                    "to resolve and live-validate the Unity offsets, signature-resolve the IL2CPP TypeInfo table, resolve all wanted SDK fields, update "
                    "configs/offsets.json and load everything into memory.");
                ImGui::Spacing();
                if (ImGui::Button("Resolve", ImVec2(120.0f, 28.0f)))
                {
                    offsetService.StartResolve();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(120.0f, 28.0f)))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }

            ImGui::SetNextWindowSize(ImVec2(780.0f, 520.0f), ImGuiCond_Appearing);
            if (ImGui::BeginPopupModal("Full offset scan log", nullptr, ImGuiWindowFlags_NoResize))
            {
                const std::string resolveLog = offsetService.ResolveLog();
                if (ImGui::Button("Copy log", ImVec2(120.0f, 28.0f)))
                    ImGui::SetClipboardText(resolveLog.c_str());
                ImGui::SameLine();
                if (ImGui::Button("Close", ImVec2(120.0f, 28.0f)))
                    ImGui::CloseCurrentPopup();
                ImGui::Spacing();
                ImGui::BeginChild("##fullOffsetScanLog", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_HorizontalScrollbar);
                ImGui::TextUnformatted(resolveLog.c_str());
                ImGui::EndChild();
                ImGui::EndPopup();
            }

            const std::string status = offsetService.Status();
            const std::string error = offsetService.LastError();
            ImGui::TextWrapped("Full scan: %s", status.c_str());
            if (!error.empty())
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f), "%s", error.c_str());

            const std::string unityStatus = unityOffsetService.Status();
            const std::string unityError = unityOffsetService.LastError();
            ImGui::TextWrapped("Unity stage: %s", unityStatus.c_str());
            if (!unityError.empty())
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.30f, 1.0f), "%s", unityError.c_str());
            ImGui::TextDisabled("File: %s", offsetService.FilePath().string().c_str());
        }

        if (menuLayout::Section("Loaded active-raid offsets"))
        {
            const auto unityEntries = unityOffsetService.Entries();
            if (unityEntries.empty())
                ImGui::TextDisabled("No active-raid offsets are loaded. Built-in Unity defaults remain active.");
            else
            {
                std::vector<std::string> groups;
                for (const auto& entry : unityEntries)
                    if (std::find(groups.begin(), groups.end(), entry.group) == groups.end())
                        groups.push_back(entry.group);

                for (const auto& group : groups)
                {
                    const auto count = std::count_if(unityEntries.begin(), unityEntries.end(), [&](const auto& entry) { return entry.group == group; });
                    const std::string label = group + " (" + std::to_string(count) + ")###unityOffsetGroup_" + group;
                    if (!ImGui::TreeNodeEx(label.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen))
                        continue;

                    const std::string tableId = "##unityOffsetTable_" + group;
                    if (ImGui::BeginTable(tableId.c_str(), 5,
                                          ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_BordersOuter | ImGuiTableFlags_RowBg |
                                              ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp))
                    {
                        ImGui::TableSetupColumn("Offset", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 90.0f);
                        ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                        ImGui::TableSetupColumn("Validation", ImGuiTableColumnFlags_WidthFixed, 90.0f);
                        ImGui::TableSetupColumn("Method", ImGuiTableColumnFlags_WidthStretch, 1.8f);
                        ImGui::TableHeadersRow();
                        for (const auto& entry : unityEntries)
                        {
                            if (entry.group != group)
                                continue;
                            ImGui::TableNextRow();
                            ImGui::TableSetColumnIndex(0);
                            ImGui::TextUnformatted(entry.name.c_str());
                            ImGui::TableSetColumnIndex(1);
                            ImGui::Text("0x%llX", static_cast<unsigned long long>(entry.value));
                            ImGui::TableSetColumnIndex(2);
                            ImGui::TextUnformatted(entry.kind.c_str());
                            ImGui::TableSetColumnIndex(3);
                            ImGui::TextColored(entry.runtimeValidated ? ImVec4(0.25f, 1.0f, 0.40f, 1.0f) : ImVec4(1.0f, 0.75f, 0.2f, 1.0f),
                                               "%s", entry.runtimeValidated ? "Validated" : "Loaded");
                            ImGui::TableSetColumnIndex(4);
                            ImGui::TextWrapped("%s", entry.method.c_str());
                        }
                        ImGui::EndTable();
                    }
                    ImGui::TreePop();
                }
            }
        }

        if (menuLayout::Section("Loaded EFT SDK offsets"))
        {
            static ImGuiTextFilter offsetFilter;
            static int setAllClassesOpen = -1;
            offsetFilter.Draw("Filter class, group or field", -FLT_MIN);
            const auto entries = offsetService.Entries();

            if (ImGui::Button("Expand all", ImVec2(105.0f, 26.0f)))
                setAllClassesOpen = 1;
            ImGui::SameLine();
            if (ImGui::Button("Collapse all", ImVec2(105.0f, 26.0f)))
                setAllClassesOpen = 0;
            ImGui::SameLine();
            ImGui::TextDisabled("%zu resolved values", entries.size());

            struct OffsetClassGroup
            {
                std::string className;
                std::vector<const EftOffsetView*> entries;
            };
            std::vector<OffsetClassGroup> classes;
            for (const auto& entry : entries)
            {
                const std::string key = entry.group + "." + entry.name;
                const std::string target = entry.typeIndex ? entry.className : entry.className + "::" + entry.fieldName;
                if (!offsetFilter.PassFilter(key.c_str()) && !offsetFilter.PassFilter(target.c_str()))
                    continue;

                auto group = std::find_if(classes.begin(), classes.end(), [&](const OffsetClassGroup& value)
                {
                    return value.className == entry.className;
                });
                if (group == classes.end())
                {
                    classes.push_back({entry.className, {}});
                    group = std::prev(classes.end());
                }
                group->entries.push_back(&entry);
            }

            for (const auto& offsetClass : classes)
            {
                if (setAllClassesOpen >= 0)
                    ImGui::SetNextItemOpen(setAllClassesOpen == 1, ImGuiCond_Always);
                else if (offsetFilter.IsActive())
                    ImGui::SetNextItemOpen(true, ImGuiCond_Always);

                const std::string classLabel = offsetClass.className + " (" + std::to_string(offsetClass.entries.size()) + ")###eftOffsetClass_" + offsetClass.className;
                if (!ImGui::TreeNodeEx(classLabel.c_str(), ImGuiTreeNodeFlags_SpanAvailWidth))
                    continue;

                const std::string tableId = "##eftOffsetTable_" + offsetClass.className;
                if (ImGui::BeginTable(tableId.c_str(), 4,
                                      ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_BordersOuter | ImGuiTableFlags_RowBg |
                                          ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingStretchProp))
                {
                    ImGui::TableSetupColumn("Offset", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                    ImGui::TableSetupColumn("Field", ImGuiTableColumnFlags_WidthStretch, 1.35f);
                    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 90.0f);
                    ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                    ImGui::TableHeadersRow();
                    for (const auto* entry : offsetClass.entries)
                    {
                        const std::string key = entry->group + "." + entry->name;
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted(key.c_str());
                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextUnformatted(entry->typeIndex ? "TypeInfo table index" : entry->fieldName.c_str());
                        ImGui::TableSetColumnIndex(2);
                        ImGui::Text("0x%llX", static_cast<unsigned long long>(entry->value));
                        ImGui::TableSetColumnIndex(3);
                        ImGui::TextUnformatted(entry->typeIndex ? "Type" : entry->staticField ? "Static" : "Field");
                    }
                    ImGui::EndTable();
                }
                ImGui::TreePop();
            }
            setAllClassesOpen = -1;

            if (ImGui::TreeNode("Raw offsets.json"))
            {
                const std::string json = offsetService.JsonText();
                if (json.empty())
                    ImGui::TextDisabled("No offsets.json is loaded yet.");
                else
                {
                    if (ImGui::Button("Copy JSON", ImVec2(110.0f, 26.0f)))
                        ImGui::SetClipboardText(json.c_str());
                    ImGui::BeginChild("##offsetJson", ImVec2(0.0f, 260.0f), true, ImGuiWindowFlags_HorizontalScrollbar);
                    ImGui::TextUnformatted(json.c_str());
                    ImGui::EndChild();
                }
                ImGui::TreePop();
            }
        }
    }
    else if (activePage == SettingsPage::Settings)
    {
        auto& aimviewConfig = g_AimViewWidget.GetConfig();
        if (menuLayout::BeginTwoColumns("##featureColumns"))
        {
            menuLayout::NextColumn();
            if (menuLayout::Section("Radar Draw"))
            {
                saveIfChanged(menuLayout::ToggleRow("Grenades", "radarGrenades", &radarGlobals::drawGrenades));
                saveIfChanged(menuLayout::AlignedTogglePairRow("Tripwires", "radarTripwires", &radarGlobals::drawTripwires, "Tripwire lines",
                                                               "radarTripwireLines", &radarGlobals::drawTripwireLine, true, radarGlobals::drawTripwires));
                saveIfChanged(menuLayout::ToggleRow("Loot", "radarLoot", &radarGlobals::drawLoot));
                saveIfChanged(menuLayout::ToggleRow("Quest helper", "radarQuest", &radarGlobals::drawQuestHelper));
                saveIfChanged(menuLayout::AlignedTogglePairRow("Player Equip", "radarPlayerEquip", &radarGlobals::drawPlayerEquip, "Hand Item", "radarHandItem",
                                                               &radarGlobals::drawHandItem, radarGlobals::getPlayerEquip));
                saveIfChanged(menuLayout::ToggleRow("Aim view", "aimView", &aimviewConfig.enabled));
                saveIfChanged(menuLayout::ToggleRow("Radar min view", "radarMinView", &radarGlobals::minimalView));
            }
            if (menuLayout::Section("Radar AimLines"))
            {
                saveIfChanged(menuLayout::SliderIntRow("Local length", "localAimLine", &radarGlobals::localAimLine, 4, 500, "%d px"));
                saveIfChanged(menuLayout::SliderIntRow("Friends length", "friendAimLine", &radarGlobals::friendAimLine, 4, 500, "%d px"));
                saveIfChanged(menuLayout::SliderIntRow("Enemies length", "enemyAimLine", &radarGlobals::enemyAimLine, 4, 500, "%d px"));
                saveIfChanged(menuLayout::ToggleFloatSliderRow("Extend aimlines", "aimLineTargets", &radarGlobals::drawAimLineTargets, "Target angle",
                                                               &radarGlobals::aimLineTargetAngle, 1.0f, 20.0f, "%.1fÂ°", true));

                ImGui::BeginDisabled(!radarGlobals::drawAimLineTargets);
                saveIfChanged(menuLayout::SliderIntRow("Looking at you range", "aimTargetRange", &radarGlobals::aimLineTargetMaxDistance, 10, 2000, "%d m"));

                static const char* const aimOverlayAlertOptions[] = {"Off", "All", "Players"};

                saveIfChanged(menuLayout::ComboRow("Fuser edge alert", "aimOverlayAlert", &espGlobals::aimOverlayAlert, aimOverlayAlertOptions,
                                                   IM_ARRAYSIZE(aimOverlayAlertOptions)));
                ImGui::EndDisabled();
            }

            if (menuLayout::Section("Radar Exfils"))
            {
                saveIfChanged(menuLayout::ToggleRow("Draw extracts", "radarExtracts", &radarGlobals::drawExfils));
                bool radarExfilOptionsChanged = false;
                if (!radarGlobals::drawExfils)
                {
                    radarExfilOptionsChanged |= radarGlobals::drawSecretExfils;
                    radarExfilOptionsChanged |= radarGlobals::drawTransitExfils;
                    radarGlobals::drawSecretExfils = false;
                    radarGlobals::drawTransitExfils = false;
                }
                radarExfilOptionsChanged |=
                    menuLayout::AlignedTogglePairRow("Secret extracts", "radarSecretExtracts", &radarGlobals::drawSecretExfils, "Transits", "radarTransits",
                                                     &radarGlobals::drawTransitExfils, radarGlobals::drawExfils, radarGlobals::drawExfils);
                saveIfChanged(radarExfilOptionsChanged);
            }

            if (menuLayout::Section("Player data"))
            {
                static const char* const tarkovDevDataModes[] = {"PVP", "PVP-SEASONAL"};

                bool changed = menuLayout::ToggleRow("Read Player Equipment", "readPlayerEquipment", &radarGlobals::getPlayerEquip);
                changed |= menuLayout::InlineToggle("Use Tarkov.dev Data", "tarkovDevInfo", &radarGlobals::getPlayerStats);
                ImGui::BeginDisabled(!radarGlobals::getPlayerStats);
                ImGui::SameLine(0.0f, 12.0f);
                ImGui::SetNextItemWidth(145.0f);
                changed |= ImGui::Combo("##tarkovDevDataMode", &radarGlobals::tarkovDevDataMode, tarkovDevDataModes, IM_ARRAYSIZE(tarkovDevDataModes));
                ImGui::EndDisabled();
                saveIfChanged(changed);
            }

            menuLayout::NextColumn();
            if (menuLayout::Section("ESP Draw & Distances"))
            {
                saveIfChanged(menuLayout::ToggleIntSliderRow("Grenades", "espGrenades", &espGlobals::drawGrenades, "Range", &espGlobals::drawGrenadesDist, 10,
                                                             400, "%d m", true));
                saveIfChanged(menuLayout::ToggleIntSliderRow("Tripwires", "espTripwires", &espGlobals::drawTripwires, "Range", &espGlobals::drawTripwiresDist,
                                                             10, 400, "%d m", true));
                saveIfChanged(
                    menuLayout::ToggleIntSliderRow("Loot", "espLoot", &espGlobals::drawLoot, "Loose", &espGlobals::drawLootDist, 5, 400, "%d m", true));
                ImGui::BeginDisabled(!espGlobals::drawLoot);
                saveIfChanged(menuLayout::RightIntSliderRow("Containers", "espContainersDist", &espGlobals::drawContainerDist, 5, 1000, "%d m"));
                saveIfChanged(menuLayout::RightIntSliderRow("Quest", "espQuestLootDist", &espGlobals::drawQuestLootDist, 5, 1000, "%d m"));
                saveIfChanged(menuLayout::RightIntSliderRow("Wishlist", "espWishlistLootDist", &espGlobals::drawWishlistLootDist, 5, 1000, "%d m"));
                saveIfChanged(menuLayout::RightIntSliderRow("Value", "espValueLootDist", &espGlobals::drawValueLootDist, 5, 1000, "%d m"));
                ImGui::EndDisabled();
                saveIfChanged(menuLayout::ToggleIntSliderRow("Corpses", "espCorpses", &espGlobals::drawCorpse, "Range", &espGlobals::drawCorpseDist, 5, 400,
                                                             "%d m", true));
                saveIfChanged(menuLayout::ToggleRow("Quest helper", "espQuest", &espGlobals::drawQuestHelper));
            }
            if (menuLayout::Section("ESP Players Draw & Distances"))
            {
                saveIfChanged(menuLayout::AlignedTogglePairRow("Player Equip", "espPlayerEquip", &espGlobals::drawPlayerEquip, "Hand Item", "espHandItem",
                                                               &espGlobals::drawHandItem, radarGlobals::getPlayerEquip));
                saveIfChanged(
                    menuLayout::AlignedTogglePairRow("Boxes", "espBoxes", &espGlobals::drawBoxPlayers, "Skeleton", "espSkeleton", &espGlobals::drawSkeletons));
                saveIfChanged(menuLayout::ToggleFloatSliderRow("Head dot", "espHeadDot", &espGlobals::drawHeadDot, "Size", &espGlobals::headDotSize, 0.5f,
                                                               10.0f, "%.1f", true, true));
                saveIfChanged(menuLayout::LeftLabelRightIntSliderRow("Players Distances", "PMC", "espPmcDist", &espGlobals::drawPmcDist, 10, 1000, "%d m"));
                saveIfChanged(menuLayout::RightIntSliderRow("PScav", "espPScavDist", &espGlobals::drawPScavDist, 10, 1000, "%d m", true));
                saveIfChanged(menuLayout::RightIntSliderRow("Scav", "espScavDist", &espGlobals::drawScavDist, 10, 1000, "%d m", true));
                saveIfChanged(menuLayout::RightIntSliderRow("Boss", "espBossDist", &espGlobals::drawBossDist, 10, 1000, "%d m", true));
                saveIfChanged(menuLayout::RightIntSliderRow("Usec", "espUsecDist", &espGlobals::drawUsecDist, 10, 1000, "%d m", true));
            }
            if (menuLayout::Section("ESP Local"))
            {
                saveIfChanged(menuLayout::ToggleRow("Crosshair", "espCrosshair", &espGlobals::drawCrosshair));
                saveIfChanged(menuLayout::ToggleRow("Draw Fireport Line", "drawFireportLine", &espGlobals::drawFireportLine));
            }

            if (menuLayout::Section("ESP Exfils"))
            {
                saveIfChanged(menuLayout::ToggleRow("Draw extracts", "espExtracts", &espGlobals::drawExfil));
                bool espExfilOptionsChanged = false;
                if (!espGlobals::drawExfil)
                {
                    espExfilOptionsChanged |= espGlobals::drawSecretExfils;
                    espExfilOptionsChanged |= espGlobals::drawTransitExfils;
                    espGlobals::drawSecretExfils = false;
                    espGlobals::drawTransitExfils = false;
                }
                espExfilOptionsChanged |=
                    menuLayout::AlignedTogglePairRow("Secret extracts", "espSecretExtracts", &espGlobals::drawSecretExfils, "Transits", "espTransits",
                                                     &espGlobals::drawTransitExfils, espGlobals::drawExfil, espGlobals::drawExfil);
                saveIfChanged(espExfilOptionsChanged);
                saveIfChanged(menuLayout::SliderIntRow("Extract range", "espExtractRange", &espGlobals::drawExfilDist, 5, 1000, "%d m", espGlobals::drawExfil));
            }
            menuLayout::EndTwoColumns();
        }
    }
    else if (activePage == SettingsPage::Hideout)
    {
        const bool inRaid = IsRaidActiveForGym();
        const bool dmaReady = memoryGlobals::dmaConnected.load(std::memory_order_acquire) &&
                              memoryGlobals::processFound.load(std::memory_order_acquire) && !mem.IsInitRunning();
        const GymSnapshot state = GYM.GetSnapshot();
        const HideoutOverviewSnapshot overview = HIDEOUT_OVERVIEW.GetSnapshot();
        const std::vector<std::int32_t> selectedHideoutAreaTypes = HIDEOUT_OVERVIEW.GetSelectedAreaTypes();
        const std::unordered_set<std::int32_t> selectedHideoutAreas(selectedHideoutAreaTypes.begin(), selectedHideoutAreaTypes.end());
        const std::vector<HideoutNeededItem> selectedHideoutItems = HIDEOUT_OVERVIEW.GetSelectedNeededItems();
        const bool inHideout = state.hideoutAreaValid || Utils::valid_pointer(overview.hideoutController);
        const bool inputDeviceReady = inputDevice.IsConnected();
        const bool resolverReady = state.resolverReady;
        const bool canEnableAutoPress = dmaReady && inputDeviceReady && !inRaid;

        std::string status = "Gym AutoPress is off";
        std::string nextAction = Utils::valid_pointer(overview.hideoutController)
            ? "Enable Gym AutoPress; the Hideout scan has already prepared its controller."
            : "Run Scan Hideout, then enable Gym AutoPress.";
        ImVec4 statusColour(0.48f, 0.48f, 0.46f, 1.0f);
        if (!dmaReady)
        {
            status = "Gym AutoPress unavailable";
            nextAction = "Connect DMA and start Escape from Tarkov.";
            statusColour = ImVec4(1.00f, 0.75f, 0.20f, 1.00f);
        }
        else if (!inputDeviceReady)
        {
            status = "Gym AutoPress unavailable";
            nextAction = "Connect MAKCU or Ferrum before enabling AutoPress.";
            statusColour = ImVec4(1.00f, 0.75f, 0.20f, 1.00f);
        }
        else if (inRaid)
        {
            status = "Gym AutoPress paused during raids";
            nextAction = "Leave the raid and enter the Hideout.";
            statusColour = ImVec4(1.00f, 0.25f, 0.25f, 1.00f);
        }
        else if (hideoutGlobals::gymAutoClick && !inHideout)
        {
            status = "Preparing 1/2 - locating the Hideout controller";
            nextAction = "Stay in the Hideout, or run Scan Hideout to prepare it immediately.";
            statusColour = ImVec4(1.00f, 0.75f, 0.20f, 1.00f);
        }
        else if (hideoutGlobals::gymAutoClick && !state.controllerValid)
        {
            status = "Preparing 2/2 - connecting to QTEController";
            nextAction = "Open Debug to see the Gym controller stage.";
            statusColour = ImVec4(1.00f, 0.75f, 0.20f, 1.00f);
        }
        else if (hideoutGlobals::gymAutoClick && !resolverReady)
        {
            status = "Gym resolver is not ready";
            nextAction = "Open Debug to see which live resolver stage is waiting.";
            statusColour = ImVec4(1.00f, 0.75f, 0.20f, 1.00f);
        }
        else if (hideoutGlobals::gymAutoClick && state.workoutActive)
        {
            status = state.circleScaleValid
                ? (state.autoClickStatus.empty() ? "Workout detected - watching the success window" : state.autoClickStatus)
                : "Workout detected - resolving the circle scale";
            nextAction = state.circleScaleValid
                ? "Continue the workout; AutoPress will click once inside the success window."
                : "No action needed; AutoPress is resolving the live circle.";
            statusColour = state.predictedSuccess ? ImVec4(0.20f, 1.00f, 0.35f, 1.00f) : ImVec4(0.35f, 0.82f, 1.00f, 1.00f);
        }
        else if (hideoutGlobals::gymAutoClick && state.spawnedListValid && state.spawnedCount > 0)
        {
            status = "Spawned QTE present - resolving live component";
            nextAction = "Debug shows the spawned object's components and resolution status.";
            statusColour = ImVec4(1.00f, 0.75f, 0.20f, 1.00f);
        }
        else if (hideoutGlobals::gymAutoClick)
        {
            status = "Armed - waiting for a Gym workout";
            nextAction = "Start the workout; AutoPress is watching the spawned QTE list.";
            statusColour = ImVec4(0.20f, 1.00f, 0.35f, 1.00f);
        }

        const auto drawStatus = [&]()
        {
            ImGui::TextColored(statusColour, "%s", status.c_str());
            ImGui::TextWrapped("Next: %s", nextAction.c_str());
        };

        if (ImGui::BeginTabBar("##hideoutTabs", ImGuiTabBarFlags_FittingPolicyResizeDown))
        {
            if (ImGui::BeginTabItem("Overview"))
            {
                if (menuLayout::Section("Hideout Scanner"))
                {
                    const bool scanning = overview.state == HideoutScanState::Queued || overview.state == HideoutScanState::Scanning;
                    ImGui::BeginDisabled(inRaid || !dmaReady || scanning);
                    if (ImGui::Button(scanning ? "Scanning..." : "Scan Hideout", ImVec2(150.0f, 0.0f)))
                        HIDEOUT_OVERVIEW.RequestScan();
                    ImGui::EndDisabled();
                    ImGui::TextColored(HideoutScanColour(overview.state), "%s", overview.message.c_str());
                    if (!overview.diagnostics.empty() && ImGui::CollapsingHeader("Scanner diagnostics"))
                    {
                        if (ImGui::SmallButton("Copy diagnostics"))
                        {
                            std::string diagnosticsText;
                            for (const std::string& line : overview.diagnostics)
                            {
                                diagnosticsText += line;
                                diagnosticsText.push_back('\n');
                            }
                            ImGui::SetClipboardText(diagnosticsText.c_str());
                        }
                        ImGui::SameLine();
                        ImGui::TextDisabled("%zu lines", overview.diagnostics.size());
                        ImGui::BeginChild("##hideoutScannerDiagnostics", ImVec2(0.0f, 220.0f), true, ImGuiWindowFlags_HorizontalScrollbar);
                        for (const std::string& line : overview.diagnostics)
                            ImGui::TextUnformatted(line.c_str());
                        if (scanning)
                            ImGui::SetScrollHereY(1.0f);
                        ImGui::EndChild();
                    }
                }

                if (overview.state == HideoutScanState::Complete && !overview.zones.empty())
                {
                    const float cardSpacing = ImGui::GetStyle().ItemSpacing.x;
                    const float cardWidth = (ImGui::GetContentRegionAvail().x - cardSpacing * 3.0f) * 0.25f;
                    HideoutMetricCard("##zonesCard", "ZONES FOUND", HideoutNumber(overview.zones.size()), ImVec4(0.35f, 0.82f, 1.00f, 1.00f), cardWidth);
                    ImGui::SameLine();
                    HideoutMetricCard("##readyCard", "READY / MAX", HideoutNumber(overview.readyZones) + " / " + HideoutNumber(overview.maxLevelZones),
                                      ImVec4(0.20f, 1.00f, 0.35f, 1.00f), cardWidth);
                    ImGui::SameLine();
                    HideoutMetricCard("##missingCard", "MISSING ITEMS", HideoutNumber(overview.missingItemCount), ImVec4(1.00f, 0.56f, 0.22f, 1.00f), cardWidth);
                    ImGui::SameLine();
                    HideoutMetricCard("##valueCard", "EST. FLEA VALUE", HideoutNumber(overview.estimatedMissingValue) + " RUB", ImVec4(0.92f, 0.72f, 0.22f, 1.00f), cardWidth);

                    const float requirementProgress = overview.totalRequirements > 0
                        ? static_cast<float>(overview.fulfilledRequirements) / static_cast<float>(overview.totalRequirements)
                        : 1.0f;
                    const std::string progressText = std::to_string(overview.fulfilledRequirements) + " / " + std::to_string(overview.totalRequirements) + " next-level requirements ready";
                    ImGui::ProgressBar(requirementProgress, ImVec2(-FLT_MIN, 0.0f), progressText.c_str());
                    ImGui::TextDisabled("Resolved through GameObjectManager and read %d area entries in %.1f ms.", overview.dictionaryCount, overview.scanMilliseconds);

                    if (ImGui::BeginTabBar("##hideoutOverviewZoneTabs", ImGuiTabBarFlags_FittingPolicyScroll))
                    {
                        if (ImGui::BeginTabItem("Summary"))
                        {
                            if (ImGui::BeginTable("##hideoutZones", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp |
                                                                          ImGuiTableFlags_ScrollY, ImVec2(0.0f, 340.0f)))
                            {
                                ImGui::TableSetupColumn("Zone", ImGuiTableColumnFlags_WidthStretch);
                                ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, 54.0f);
                                ImGui::TableSetupColumn("Next", ImGuiTableColumnFlags_WidthFixed, 54.0f);
                                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch);
                                ImGui::TableSetupColumn("Requirements", ImGuiTableColumnFlags_WidthFixed, 104.0f);
                                ImGui::TableSetupColumn("Next stage", ImGuiTableColumnFlags_WidthFixed, 76.0f);
                                ImGui::TableHeadersRow();
                                for (const HideoutZoneInfo& zone : overview.zones)
                                {
                                    const int fulfilled = static_cast<int>(std::count_if(zone.requirements.begin(), zone.requirements.end(),
                                        [](const HideoutRequirementInfo& requirement) { return requirement.fulfilled; }));
                                    ImGui::TableNextRow();
                                    ImGui::TableSetColumnIndex(0);
                                    ImGui::TextUnformatted(HideoutAreaName(zone.areaType));
                                    ImGui::TableSetColumnIndex(1);
                                    ImGui::Text("%d", zone.currentLevel);
                                    ImGui::TableSetColumnIndex(2);
                                    if (zone.maxLevel) ImGui::TextUnformatted("-"); else ImGui::Text("%d", zone.currentLevel + 1);
                                    ImGui::TableSetColumnIndex(3);
                                    ImGui::TextColored(HideoutStatusColour(zone.status), "%s", HideoutAreaStatusName(zone.status));
                                    ImGui::TableSetColumnIndex(4);
                                    if (zone.maxLevel) ImGui::TextUnformatted("Complete");
                                    else ImGui::Text("%d / %d", fulfilled, static_cast<int>(zone.requirements.size()));
                                    ImGui::TableSetColumnIndex(5);
                                    ImGui::TextColored(zone.nextStageValid || zone.maxLevel ? ImVec4(0.20f, 1.00f, 0.35f, 1.00f) : ImVec4(1.00f, 0.48f, 0.25f, 1.00f),
                                                       "%s", zone.maxLevel ? "MAX" : zone.nextStageValid ? "OK" : "NO DATA");
                                }
                                ImGui::EndTable();
                            }

                            if (ImGui::TreeNode("Resolver details"))
                            {
                                if (ImGui::BeginTable("##hideoutResolverDetails", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                                {
                                    GymAddressRow("HideoutController", overview.hideoutController);
                                    GymAddressRow("Area dictionary", overview.areasDictionary);
                                    GymValueLabel("Area entries");
                                    ImGui::Text("%d", overview.dictionaryCount);
                                    ImGui::EndTable();
                                }
                                ImGui::TreePop();
                            }
                            ImGui::EndTabItem();
                        }

                        if (ImGui::BeginTabItem("Needed Items"))
                        {
                            if (menuLayout::Section("Loot Scan Filter"))
                            {
                                bool filterChanged = menuLayout::ToggleRow("Mark needed items as wanted", "hideoutNeededLootFilter", &hideoutGlobals::neededLootFilterEnabled);
                                filterChanged |= menuLayout::ColourRow("Wanted colour", "hideoutNeededLootColour", (float*)&hideoutGlobals::neededLootFilterColour);
                                if (filterChanged)
                                    configManager.SaveConfig();

                                ImGui::TextDisabled("Uses %zu item types from %zu selected areas.", selectedHideoutItems.size(), selectedHideoutAreaTypes.size());
                                if (overview.neededItems.empty())
                                    ImGui::TextDisabled("Run Scan Hideout to populate this filter.");
                            }

                            ImGui::SeparatorText("Areas included in the parts filter");
                            ImGui::TextDisabled("Tick only the upgrades you want to collect parts for. Area choices remain until the app closes.");
                            if (ImGui::Button("Select all with missing parts"))
                            {
                                for (const HideoutZoneInfo& zone : overview.zones)
                                {
                                    const bool hasMissingParts = std::any_of(zone.requirements.begin(), zone.requirements.end(), [](const HideoutRequirementInfo& requirement)
                                    {
                                        return (requirement.kind == HideoutRequirementKind::Item || requirement.kind == HideoutRequirementKind::Tool) &&
                                            requirement.requiredCount > requirement.currentCount;
                                    });
                                    if (hasMissingParts)
                                        HIDEOUT_OVERVIEW.SetAreaSelected(zone.areaType, true);
                                }
                            }
                            ImGui::SameLine();
                            if (ImGui::Button("Clear selection"))
                            {
                                for (const std::int32_t areaType : selectedHideoutAreaTypes)
                                    HIDEOUT_OVERVIEW.SetAreaSelected(areaType, false);
                            }

                            if (ImGui::BeginTable("##hideoutAreaFilterSelection", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame))
                            {
                                int areaColumn = 0;
                                for (const HideoutZoneInfo& zone : overview.zones)
                                {
                                    const int missingPartTypes = static_cast<int>(std::count_if(zone.requirements.begin(), zone.requirements.end(), [](const HideoutRequirementInfo& requirement)
                                    {
                                        return (requirement.kind == HideoutRequirementKind::Item || requirement.kind == HideoutRequirementKind::Tool) &&
                                            requirement.requiredCount > requirement.currentCount;
                                    }));
                                    if (missingPartTypes == 0)
                                        continue;

                                    if (areaColumn % 3 == 0)
                                        ImGui::TableNextRow();
                                    ImGui::TableSetColumnIndex(areaColumn % 3);
                                    bool selected = selectedHideoutAreas.contains(zone.areaType);
                                    ImGui::PushID(zone.areaType);
                                    if (ImGui::Checkbox("##selected", &selected))
                                        HIDEOUT_OVERVIEW.SetAreaSelected(zone.areaType, selected);
                                    ImGui::SameLine();
                                    ImGui::Text("%s", HideoutAreaName(zone.areaType));
                                    ImGui::SameLine();
                                    ImGui::TextDisabled("(%d)", missingPartTypes);
                                    ImGui::PopID();
                                    ++areaColumn;
                                }
                                ImGui::EndTable();
                            }

                            ImGui::SeparatorText("Selected upgrade parts");
                            ImGui::TextDisabled("Shared stash counts are de-duplicated by item ID. Need uses the largest shortage across the selected area upgrades.");
                            if (selectedHideoutAreaTypes.empty())
                            {
                                ImGui::TextDisabled("Select one or more areas above to populate the parts filter.");
                            }
                            else if (selectedHideoutItems.empty())
                            {
                                ImGui::TextColored(ImVec4(0.20f, 1.00f, 0.35f, 1.00f), "No missing item or tool requirements were found for the selected upgrades.");
                            }
                            else if (ImGui::BeginTable("##hideoutNeededItems", 7, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                                                                   ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY, ImVec2(0.0f, 360.0f)))
                            {
                                ImGui::TableSetupColumn("Item", ImGuiTableColumnFlags_WidthStretch);
                                ImGui::TableSetupColumn("Have", ImGuiTableColumnFlags_WidthFixed, 55.0f);
                                ImGui::TableSetupColumn("Required", ImGuiTableColumnFlags_WidthFixed, 68.0f);
                                ImGui::TableSetupColumn("Need", ImGuiTableColumnFlags_WidthFixed, 55.0f);
                                ImGui::TableSetupColumn("Flea each", ImGuiTableColumnFlags_WidthFixed, 88.0f);
                                ImGui::TableSetupColumn("Est. total", ImGuiTableColumnFlags_WidthFixed, 96.0f);
                                ImGui::TableSetupColumn("Used by", ImGuiTableColumnFlags_WidthStretch);
                                ImGui::TableHeadersRow();
                                for (const HideoutNeededItem& item : selectedHideoutItems)
                                {
                                    const std::int64_t total = static_cast<std::int64_t>(item.stillNeeded) * item.marketPrice;
                                    ImGui::TableNextRow();
                                    ImGui::TableSetColumnIndex(0);
                                    ImGui::TextUnformatted(item.itemName.c_str());
                                    if (ImGui::IsItemHovered())
                                        ImGui::SetTooltip("Template ID: %s", item.itemTemplateId.c_str());
                                    ImGui::TableSetColumnIndex(1);
                                    ImGui::Text("%d", item.currentCount);
                                    ImGui::TableSetColumnIndex(2);
                                    ImGui::Text("%d", item.requiredCount);
                                    ImGui::TableSetColumnIndex(3);
                                    ImGui::TextColored(ImVec4(1.00f, 0.48f, 0.25f, 1.00f), "%d", item.stillNeeded);
                                    ImGui::TableSetColumnIndex(4);
                                    ImGui::Text("%s", item.marketPrice > 0 ? HideoutNumber(item.marketPrice).c_str() : "-");
                                    ImGui::TableSetColumnIndex(5);
                                    ImGui::Text("%s", total > 0 ? HideoutNumber(total).c_str() : "-");
                                    ImGui::TableSetColumnIndex(6);
                                    const std::string zones = HideoutJoinZones(item.zones);
                                    ImGui::TextWrapped("%s", zones.c_str());
                                }
                                ImGui::EndTable();
                            }
                            ImGui::EndTabItem();
                        }

                        for (const HideoutZoneInfo& zone : overview.zones)
                        {
                            const std::string tabLabel = std::string(HideoutAreaName(zone.areaType)) + "##zone" + std::to_string(zone.areaType);
                            if (!ImGui::BeginTabItem(tabLabel.c_str()))
                                continue;
                            ImGui::PushID(zone.areaType);
                            ImGui::TextColored(HideoutStatusColour(zone.status), "%s", HideoutAreaStatusName(zone.status));
                            ImGui::SameLine();
                            if (zone.maxLevel)
                                ImGui::Text("| Level %d | Complete", zone.currentLevel);
                            else
                                ImGui::Text("| Level %d -> %d", zone.currentLevel, zone.currentLevel + 1);

                            const int fulfilled = static_cast<int>(std::count_if(zone.requirements.begin(), zone.requirements.end(),
                                [](const HideoutRequirementInfo& requirement) { return requirement.fulfilled; }));
                            const float zoneProgress = zone.requirements.empty() ? (zone.maxLevel ? 1.0f : 0.0f)
                                : static_cast<float>(fulfilled) / static_cast<float>(zone.requirements.size());
                            const std::string zoneProgressText = zone.maxLevel ? "Maximum level" : std::to_string(fulfilled) + " / " +
                                std::to_string(zone.requirements.size()) + " requirements ready";
                            ImGui::ProgressBar(zoneProgress, ImVec2(-FLT_MIN, 0.0f), zoneProgressText.c_str());

                            DrawHideoutRequirements(zone);

                            if (ImGui::TreeNode("Memory details"))
                            {
                                if (ImGui::BeginTable("##zoneMemory", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                                {
                                    GymAddressRow("Area", zone.area);
                                    GymAddressRow("Data", zone.data);
                                    GymAddressRow("Levels", zone.levels);
                                    GymAddressRow("Next level", zone.nextLevel);
                                    GymAddressRow("Stage", zone.stage);
                                    GymValueLabel("Area enum");
                                    ImGui::Text("%d", zone.areaType);
                                    GymValueLabel("Status enum");
                                    ImGui::Text("%d", zone.status);
                                    ImGui::EndTable();
                                }
                                ImGui::TreePop();
                            }
                            ImGui::PopID();
                            ImGui::EndTabItem();
                        }
                        ImGui::EndTabBar();
                    }
                }
                else if (overview.state == HideoutScanState::Idle)
                {
                    if (menuLayout::Section("What the scan collects"))
                    {
                        ImGui::BulletText("All Hideout zones, current levels and construction / upgrade states");
                        ImGui::BulletText("The next level for every zone and all readable requirements");
                        ImGui::BulletText("Owned versus required item counts, with item names and flea estimates");
                        ImGui::BulletText("A combined shopping list shared across every zone upgrade");
                    }
                }
                ImGui::EndTabItem();
            }

            if (ImGui::BeginTabItem("Gym"))
            {
                if (ImGui::BeginTabBar("##gymTabs", ImGuiTabBarFlags_FittingPolicyResizeDown))
                {
                    if (ImGui::BeginTabItem("AutoPress"))
                    {
                        if (menuLayout::Section("Gym AutoPress"))
                        {
                            ImGui::BeginDisabled(!hideoutGlobals::gymAutoClick && !canEnableAutoPress);
                            const bool changed = menuLayout::ToggleRow("Enable Gym AutoPress", "gymAutoPressEnabled", &hideoutGlobals::gymAutoClick);
                            ImGui::EndDisabled();

                            if (changed)
                            {
                                hideoutGlobals::gymEnabled = hideoutGlobals::gymAutoClick;
                                GYM.Configure(hideoutGlobals::gymEnabled, hideoutGlobals::gymAutoClick && inputDeviceReady, inRaid, dmaReady);
                            }

                            ImGui::TextDisabled("Arms a one-click watcher for the next Gym QTE. It only clicks when the shrinking circle enters the success window.");
                        }

                        if (menuLayout::Section("Status"))
                        {
                            drawStatus();
                            if (ImGui::BeginTable("##gymReadiness", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                            {
                                GymStageRow("DMA / game process", dmaReady, true);
                                GymStageRow("MAKCU / Ferrum", inputDeviceReady, dmaReady);
                                GymStageRow("Hideout prepared", inHideout, hideoutGlobals::gymAutoClick && dmaReady && inputDeviceReady);
                                GymStageRow("Live QTE watcher", resolverReady, hideoutGlobals::gymAutoClick && inHideout);
                                ImGui::EndTable();
                            }
                        }

                        ImGui::EndTabItem();
                    }

                    if (ImGui::BeginTabItem("Debug"))
                    {
                        drawStatus();

                        if (menuLayout::Section("Preparation"))
                        {
                            if (ImGui::BeginTable("##gymPreparation", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                            {
                                GymStageRow("DMA / game process", dmaReady, true);
                                GymStageRow("Input device", inputDeviceReady, dmaReady);
                                GymStageRow("HideoutController", Utils::valid_pointer(state.hideoutController), hideoutGlobals::gymAutoClick && dmaReady);
                                GymStageRow("Gym area", state.hideoutAreaValid && Utils::valid_pointer(state.hideoutController), true);
                                GymStageRow("QTEController", state.controllerValid, true);
                                GymStageRow("Circle class", state.shrinkingCircleClassValid, state.typeInfoValid);
                                GymStageRow("Live QTE list", state.spawnedListValid, state.controllerValid);
                                GymStageRow("Live QTE resolved", state.workoutActive, true);
                                GymBoolRow("Scale movement observed", state.circleAnimating);
                                GymStageRow("Circle scale readable", state.workoutActive && state.circleScaleValid, true);
                                ImGui::EndTable();
                            }
                        }

                        if (menuLayout::Section("Controller chain"))
                        {
                            if (ImGui::BeginTable("##gymControllerChain", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                            {
                                GymAddressRow("HideoutController", state.hideoutController);
                                GymAddressRow("Gym area", state.hideoutArea);
                                GymAddressRow("WorkoutBehaviour", state.workoutBehaviour);
                                GymAddressRow("QTEController", state.qteController);
                                GymAddressRow("ShrinkingCircle class", state.shrinkingCircleClass);
                                GymValueLabel("QTE templates");
                                ImGui::Text("%d entries / %d action pointers", state.qteTemplateCount, state.qteTemplateCircleActions);
                                GymValueLabel("Template resolver");
                                ImGui::TextWrapped("%s", state.qteTemplateStatus.empty() ? "-" : state.qteTemplateStatus.c_str());
                                GymAddressRow("Template action (diagnostic only)", state.templateCircle);
                                GymAddressRow("Template native component", state.templateNative);
                                GymValueLabel("Component link");
                                ImGui::TextWrapped("%s", state.componentLinkStatus.empty() ? "Waiting for template" : state.componentLinkStatus.c_str());
                                GymValueLabel("Component link log");
                                ImGui::TextWrapped("%s", state.componentLinkLog.empty() ? "-" : state.componentLinkLog.c_str());
                                GymValueLabel("QTE data");
                                ImGui::Text("%d records / %d Gym / %d events", state.qteDataCount, state.gymQteDataCount, state.quickTimeEventCount);
                                GymValueLabel("QTE data details");
                                ImGui::TextWrapped("%s", state.qteDataStatus.empty() ? "-" : state.qteDataStatus.c_str());
                                GymValueLabel("Resolver stage");
                                ImGui::TextWrapped("%s", state.controllerResolver.empty() ? "-" : state.controllerResolver.c_str());
                                ImGui::EndTable();
                            }
                        }

                        if (menuLayout::Section("Live QTE"))
                        {
                            if (ImGui::BeginTable("##gymLiveQte", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                            {
                                GymAddressRow("spawnedQtes", state.spawnedQtes);
                                GymValueLabel("Collection type");
                                ImGui::TextUnformatted(state.spawnedCollectionType.empty() ? "-" : state.spawnedCollectionType.c_str());
                                GymValueLabel("Collection layout");
                                ImGui::TextUnformatted(state.spawnedCollectionLayout.empty() ? "-" : state.spawnedCollectionLayout.c_str());
                                GymValueLabel("QTE list entries");
                                ImGui::Text("%d", state.spawnedCount);
                                GymValueLabel("Spawned classes");
                                ImGui::TextWrapped("%s", state.spawnedClassNames.empty() ? "-" : state.spawnedClassNames.c_str());
                                GymValueLabel("Child search");
                                ImGui::TextWrapped("%s", state.childSearchStatus.empty() ? "-" : state.childSearchStatus.c_str());
                                GymValueLabel("Recent GOM checked");
                                ImGui::Text("%d", state.directObjectScanCount);
                                GymValueLabel("Last update");
                                ImGui::Text("%.1f ms", state.updateMilliseconds);
                                GymValueLabel("Scale sample interval");
                                ImGui::Text("%.1f ms", state.sampleIntervalMilliseconds);
                                GymBoolRow("Validated component reused", state.liveComponentCached);
                                GymAddressRow("Live ShrinkingCircleQTE", state.shrinkingCircleValid ? state.shrinkingCircle : 0);
                                GymValueLabel("Live selection");
                                ImGui::TextUnformatted(state.workoutActive ? "Resolved from spawned list" : state.spawnedCount > 0 ? "Resolving spawned component" : "No spawned QTE");
                                GymValueLabel("Circle source");
                                ImGui::TextUnformatted(state.circleResolver.empty() ? "-" : state.circleResolver.c_str());
                                GymValueLabel("Scale source");
                                ImGui::TextUnformatted(state.scaleResolver.empty() ? "-" : state.scaleResolver.c_str());
                                GymValueLabel("Current scale");
                                if (state.circleScaleValid)
                                    ImGui::Text("%.6f", state.circleScale.x);
                                else
                                    ImGui::TextDisabled("N/A");
                                GymValueLabel("Dynamic outer scale");
                                if (state.outerCircleScaleValid)
                                    ImGui::Text("%.6f, %.6f, %.6f", state.outerCircleScale.x, state.outerCircleScale.y, state.outerCircleScale.z);
                                else
                                    ImGui::TextUnformatted("unavailable");
                                GymValueLabel("Initial outer scale");
                                ImGui::Text("%.6f, %.6f, %.6f", state.initialDynamicOuterScale.x, state.initialDynamicOuterScale.y, state.initialDynamicOuterScale.z);
                                GymBoolRow("Initial state cached", state.initialStateCached);
                                GymValueLabel("Dynamic image fill probe");
                                if (state.dynamicImageFillValid)
                                    ImGui::Text("%.6f", state.dynamicImageFill);
                                else
                                    ImGui::TextUnformatted("unavailable");
                                GymValueLabel("Success window");
                                ImGui::Text("%.6f - %.6f", state.successWindowMinimum, state.successWindowMaximum);
                                GymBoolRow("Calculated window", state.calculatedSuccessWindow);
                                GymBoolRow("Inside success window", state.predictedSuccess);
                                ImGui::EndTable();
                            }
                        }

                        if (ImGui::CollapsingHeader("Fallback diagnostics"))
                        {
                            if (ImGui::BeginTable("##gymFallback", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                            {
                                GymAddressRow("GameObjectManager", state.gameObjectManager);
                                GymValueLabel("GOM objects checked");
                                ImGui::Text("%d", state.directObjectScanCount);
                                GymValueLabel("Worker updates");
                                ImGui::Text("%llu", static_cast<unsigned long long>(state.updateSerial));
                                ImGui::EndTable();
                            }
                        }

                        if (menuLayout::Section("AutoPress activity"))
                        {
                            if (ImGui::BeginTable("##gymAutoPressActivity", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                            {
                                GymBoolRow("Enabled", state.autoClickEnabled);
                                GymBoolRow("Input connected", state.inputDeviceConnected);
                                GymValueLabel("Clicks sent");
                                ImGui::Text("%llu", static_cast<unsigned long long>(state.autoClickCount));
                                GymBoolRow("Last input dispatch succeeded", state.lastAutoClickSucceeded);
                                GymValueLabel("Last scale read to click call");
                                ImGui::Text("%.2f ms", state.lastClickSampleAgeMilliseconds);
                                GymValueLabel("Last click call (includes hold/release)");
                                ImGui::Text("%.1f ms", state.lastClickDurationMilliseconds);
                                GymValueLabel("Current activity");
                                ImGui::TextWrapped("%s", state.autoClickStatus.empty() ? "-" : state.autoClickStatus.c_str());
                                GymValueLabel("Last click event");
                                ImGui::TextWrapped("%s", state.lastAutoClickEvent.empty() ? "-" : state.lastAutoClickEvent.c_str());
                                GymValueLabel("Last completed circle");
                                ImGui::TextWrapped("%s", state.lastCircleTiming.empty() ? "Waiting for a completed circle" : state.lastCircleTiming.c_str());
                                GymValueLabel("Circle timing log");
                                ImGui::TextWrapped("%s", state.circleTimingLog.empty() ? "Disabled" : state.circleTimingLog.c_str());
                                ImGui::EndTable();
                            }
                        }
                        ImGui::EndTabItem();
                    }
                    ImGui::EndTabBar();
                }
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    else if (activePage == SettingsPage::Appearance)
    {
        if (menuLayout::Section("Appearance Editor"))
            RenderMarkerEditorPanel();

        if (menuLayout::Section("Fuser distance fading"))
        {
            bool fadeChanged = menuLayout::ToggleRow("Enable fading", "fuserDistanceFadeEnabled", &espGlobals::fuserDistanceFadeEnabled);
            fadeChanged |= menuLayout::SliderIntRow("Fade starts", "fuserFadeStartDistance", &espGlobals::fuserFadeStartDistance, 0, 999, "%d m", espGlobals::fuserDistanceFadeEnabled);
            fadeChanged |= menuLayout::SliderIntRow("Fade reaches minimum", "fuserFadeEndDistance", &espGlobals::fuserFadeEndDistance, 1, 1000, "%d m", espGlobals::fuserDistanceFadeEnabled);
            fadeChanged |= menuLayout::SliderIntRow("Minimum opacity", "fuserFadeMinimumOpacity", &espGlobals::fuserFadeMinimumOpacity, 0, 100, "%d%%", espGlobals::fuserDistanceFadeEnabled);

            espGlobals::fuserFadeStartDistance = std::clamp(espGlobals::fuserFadeStartDistance, 0, 999);
            espGlobals::fuserFadeEndDistance = std::clamp(espGlobals::fuserFadeEndDistance, espGlobals::fuserFadeStartDistance + 1, 1000);
            espGlobals::fuserFadeMinimumOpacity = std::clamp(espGlobals::fuserFadeMinimumOpacity, 0, 100);
            saveIfChanged(fadeChanged);
            ImGui::TextDisabled("Players, loot, quests, tripwires and extracts only.");
        }
    }
    else if (activePage == SettingsPage::Keybinds)
    {
        if (menuLayout::Section("Controls"))
        {
            if (keyManager::DrawKeyBindingRow(keyGlobals::aimKey, "Aim key"))
                configManager.SaveConfig();
            if (keyManager::DrawKeyBindingRow(keyGlobals::toggleAim, "Toggle aim"))
                configManager.SaveConfig();
            if (keyManager::DrawKeyBindingRow(keyGlobals::toggleFollow, "Toggle follow"))
                configManager.SaveConfig();
            if (keyManager::DrawKeyBindingRow(keyGlobals::followPlayerInFov, "Follow player in FOV"))
                configManager.SaveConfig();
            if (keyManager::DrawKeyBindingRow(keyGlobals::battleMode, "Battle mode"))
                configManager.SaveConfig();
            if (keyManager::DrawKeyBindingRow(keyGlobals::toggleRadarMinView, "Toggle radar min view"))
                configManager.SaveConfig();
        }
    }
    else
    {
        if (menuLayout::Section("Advanced DMA Settings"))
        {
            bool changed = false;
            changed |= menuLayout::SliderIntRow("Loot Init Speed", "lootInitSpeed", &memoryGlobals::lootInitSpeed, 1, 5, "%d");
            changed |= menuLayout::SliderIntRow("Loot Update Speed", "lootUpdateSpeed", &memoryGlobals::lootUpdateSpeed, 1, 5, "%d");

            memoryGlobals::lootInitSpeed = std::clamp(memoryGlobals::lootInitSpeed, 1, 5);
            memoryGlobals::lootUpdateSpeed = std::clamp(memoryGlobals::lootUpdateSpeed, 1, 5);

            if (changed)
            {
                memoryGlobals::applyLootUpdateSpeed();
                Loot.requestImmediateRefresh();
                configManager.SaveConfig();
            }

        }

        if (menuLayout::Section("Static visibility (Factory)"))
        {
            bool changed = false;
            changed |= menuLayout::ToggleRow("Enable collision visibility", "atlasVisibilityEnabled", &atlasVisibilityGlobals::enabled);

            ImGui::BeginDisabled(!atlasVisibilityGlobals::enabled);
            changed |= menuLayout::SliderIntRow("Maximum range", "atlasVisibilityRange", &atlasVisibilityGlobals::maxDistance, 10, 500, "%d m");
            ImGui::EndDisabled();

            ImGui::TextDisabled("%s", atlasVisibility.getStatusText().c_str());
            saveIfChanged(changed);
        }
    }

    menuLayout::PopContentInset();
    ImGui::EndChild();
    ImGui::End();
}

std::string formatDataRate(size_t bytes)
{
    const char* suffix[] = {"B/s", "KB/s", "MB/s", "GB/s", "TB/s"};
    size_t i = 0;
    double dblBytes = static_cast<double>(bytes);

    while (dblBytes >= 1024 && i < 4)
    {
        dblBytes /= 1024;
        i++;
    }

    char formatted[32];
    snprintf(formatted, sizeof(formatted), "%.2f %s", dblBytes, suffix[i]);
    return std::string(formatted);
}

static void renderBottomInfo()
{
    // view port
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const bool waitingSnowVisible = !appGlobals::runRadar.load(std::memory_order_acquire);
    if (waitingSnowVisible)
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.02f, 0.03f, 0.05f, 1.0f));

    // Render our app version always
    ImGui::SetCursorPos(ImVec2(viewport->Size.x - 150, viewport->Size.y - 30));
    ImGui::Text("MeatyEFT: %s", globals::appVersion);

    // Render DMA Stats if selected
    // Data
    if (memoryGlobals::dmaShowStats)
    {
        ImGui::SetCursorPos(ImVec2(viewport->Size.x - viewport->Size.x + 20, viewport->Size.y - 30));
        ImGui::Text(mem.GetTrafficStatsString().c_str());
    }

    if (waitingSnowVisible)
        ImGui::PopStyleColor();
}
// Helper function to convert MessageLevel to string
std::string messageLevelToString(MessageLevel level)
{
    switch (level)
    {
    case MessageLevel::INFO:
        return "INFO";
    case MessageLevel::NOTICE:
        return "NOTICE";
    case MessageLevel::WARN:
        return "WARN";
    case MessageLevel::ERR:
        return "ERROR";
    default:
        return "UNKNOWN";
    }
}

int CountNonZeroEntries(const uint64_t* buffer, int size)
{
    int count = 0;
    for (int i = 0; i < size; ++i)
    {
        if (buffer[i] != 0)
        {
            ++count;
        }
    }
    return count;
}

// Function to convert glm::mat4 to string
std::string Mat4ToString(const glm::highp_mat4& mat)
{
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    for (int i = 0; i < 4; ++i)
    {
        const glm::vec4& row = glm::row(mat, i);
        oss << "[" << row.x << ", " << row.y << ", " << row.z << ", " << row.w << "]\n";
    }
    return oss.str();
}

// Function to display matrix as tooltip in ImGui
void ShowMatrixTooltip(const glm::highp_mat4& mat)
{
    if (ImGui::IsItemHovered())
    {
        ImGui::BeginTooltip();
        ImGui::TextUnformatted(Mat4ToString(mat).c_str());
        ImGui::EndTooltip();
    }
}

// helpers for debug camera
static const char* BoolText(bool v)
{
    return v ? "TRUE" : "FALSE";
}

static void DebugTextBool(const char* label, bool value)
{
    ImGui::Text("%s: %s", label, BoolText(value));
}

static void DebugTextPtr(const char* label, uint64_t ptr)
{
    const bool valid = Utils::valid_pointer(ptr);

    ImGui::Text("%s: 0x%llX  [%s]", label, static_cast<unsigned long long>(ptr), valid ? "VALID" : "INVALID");
}

static bool DebugMatrixLooksValid(const glm::highp_mat4& m)
{
    constexpr float kMaxElementValue = 100000.0f;
    constexpr float kNonZeroEpsilon = 0.00001f;
    std::array<bool, 4> populatedColumns{};
    std::array<bool, 4> populatedRows{};

    for (int c = 0; c < 4; ++c)
    {
        for (int r = 0; r < 4; ++r)
        {
            const float v = m[c][r];

            if (!std::isfinite(v))
                return false;

            const float av = std::fabs(v);

            if (av > kMaxElementValue)
                return false;

            if (av > kNonZeroEpsilon)
            {
                populatedColumns[static_cast<std::size_t>(c)] = true;
                populatedRows[static_cast<std::size_t>(r)] = true;
            }
        }
    }

    return std::all_of(populatedColumns.begin(), populatedColumns.end(), [](bool populated) { return populated; }) &&
           std::all_of(populatedRows.begin(), populatedRows.end(), [](bool populated) { return populated; });
}

static void DebugMatrixSummary(const char* label, const glm::highp_mat4& m)
{
    const bool valid = DebugMatrixLooksValid(m);

    ImGui::Text("%s: %s  (hover)", label, valid ? "VALID" : "INVALID");

    if (ImGui::IsItemHovered())
        ShowMatrixTooltip(m);
}

static void renderDebugWindow()
{
    enum class DebugPage : int
    {
        Overview,
        Console,
        Performance,
        Memory,
        Map,
        Support
    };
    static DebugPage activePage = DebugPage::Overview;
    std::string windowNameMain = "Debug";
    const ImGuiWindowFlags flagss = ImGuiWindowFlags_NoCollapse | menuLayout::WidgetMovementFlags(globals::debugWindow);

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    menuLayout::PrepareRightToolbarWindow(globals::debugWindow, windowNameMain.c_str(), ImVec2(980.0f, 680.0f), globals::appWindowAlpha);
    ImGui::SetNextWindowSize(ImVec2(980.0f, 680.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(720.0f, 480.0f), ImVec2(viewport->Size.x - 40.0f, viewport->Size.y - 40.0f));

    if (ImGui::Begin(windowNameMain.c_str(), &appMenu::widgetDebug, flagss))
    {
        if (menuLayout::RenderWidgetTitleBarControls(globals::debugWindow))
            configManager.SaveConfig();

        ImGui::BeginChild("##debugNavigation", ImVec2(0.0f, 42.0f), false);
        const auto nav = [&](const char* icon, const char* label, DebugPage page)
        {
            if (menuLayout::TopTabButton(icon, label, activePage == page))
                activePage = page;
            ImGui::SameLine();
        };
        nav(ICON_FA_HEART_PULSE, "Overview", DebugPage::Overview);
        nav(ICON_FA_TERMINAL, "Console", DebugPage::Console);
        nav(ICON_FA_GAUGE, "Performance", DebugPage::Performance);
        nav(ICON_FA_DATABASE, "Modules", DebugPage::Memory);
        nav(ICON_FA_MAP, "Map", DebugPage::Map);
        nav(ICON_FA_HEADSET, "Support", DebugPage::Support);
        ImGui::EndChild();
        ImGui::BeginChild("##debugContent", ImVec2(0.0f, 0.0f), false);
        menuLayout::PushContentInset();
        if (activePage == DebugPage::Overview)
        {
            static SupportHealthSnapshot health;
            static auto lastHealthRefresh = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();

            if (lastHealthRefresh == std::chrono::steady_clock::time_point{} || now - lastHealthRefresh >= std::chrono::milliseconds(500))
            {
                health = CaptureSupportHealthSnapshot();
                lastHealthRefresh = now;
            }

            const bool healthy = health.errorCount == 0 && health.warningCount == 0;
            const ImVec4 headlineColour = health.errorCount > 0   ? ImVec4(1.0f, 0.30f, 0.30f, 1.0f)
                                          : health.warningCount > 0 ? ImVec4(1.0f, 0.72f, 0.20f, 1.0f)
                                                                    : ImVec4(0.35f, 0.90f, 0.45f, 1.0f);

            ImGui::TextColored(headlineColour, healthy ? "All active systems look healthy" : "%zu error(s), %zu warning(s)", health.errorCount,
                               health.warningCount);
            ImGui::TextDisabled("This page is a quick health check. Modules contains the detailed live views; Support creates a complete report.");
            ImGui::Spacing();

            if (ImGui::BeginTable("##debugHealthOverview", 3,
                                  ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("Module", ImGuiTableColumnFlags_WidthFixed, 150.0f);
                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 130.0f);
                ImGui::TableSetupColumn("Details", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();

                for (const SupportHealthItem& item : health.items)
                {
                    ImVec4 colour(0.60f, 0.62f, 0.68f, 1.0f);
                    if (item.level == SupportHealthLevel::Good)
                        colour = ImVec4(0.35f, 0.90f, 0.45f, 1.0f);
                    else if (item.level == SupportHealthLevel::Warning)
                        colour = ImVec4(1.0f, 0.72f, 0.20f, 1.0f);
                    else if (item.level == SupportHealthLevel::Error)
                        colour = ImVec4(1.0f, 0.30f, 0.30f, 1.0f);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(item.module.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextColored(colour, "%s", item.status.c_str());
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextUnformatted(item.detail.c_str());
                }

                ImGui::EndTable();
            }

            ImGui::Spacing();
            ImGui::SeparatorText("Where to look next");
            if (ImGui::Button("Open module diagnostics"))
                activePage = DebugPage::Memory;
            ImGui::SameLine();
            if (ImGui::Button("Open performance timings"))
                activePage = DebugPage::Performance;
            ImGui::SameLine();
            if (ImGui::Button("Create support report"))
                activePage = DebugPage::Support;

            ImGui::Spacing();
            ImGui::TextDisabled("Slow DMA and task timings are retained in Performance without being printed as warning spam.");
        }
        if (activePage == DebugPage::Console)
        {
            static bool showInfo = true;
            static bool showNotice = true;
            static bool showWarn = true;
            static bool showError = true;
            static bool pauseConsole = false;
            static bool autoScroll = true;
            static ImGuiTextFilter consoleFilter;
            static std::vector<Message> displayMessages;

            if (!pauseConsole || displayMessages.empty())
                displayMessages = LOGS.getMessages();

            std::size_t infoCount = 0;
            std::size_t noticeCount = 0;
            std::size_t warnCount = 0;
            std::size_t errorCount = 0;

            for (const Message& message : displayMessages)
            {
                switch (message.level)
                {
                case MessageLevel::INFO:
                    ++infoCount;
                    break;
                case MessageLevel::NOTICE:
                    ++noticeCount;
                    break;
                case MessageLevel::WARN:
                    ++warnCount;
                    break;
                case MessageLevel::ERR:
                    ++errorCount;
                    break;
                }
            }

            ImGui::Checkbox("Info", &showInfo);
            ImGui::SameLine();
            ImGui::Checkbox("Notices", &showNotice);
            ImGui::SameLine();
            ImGui::Checkbox("Warnings", &showWarn);
            ImGui::SameLine();
            ImGui::Checkbox("Errors", &showError);
            ImGui::SameLine();
            ImGui::Checkbox("Pause", &pauseConsole);
            ImGui::SameLine();
            ImGui::Checkbox("Auto-scroll", &autoScroll);

            bool logSlowTimings = PerfMonitor::Instance().IsConsoleLoggingEnabled();
            if (ImGui::Checkbox("Print slow timings", &logSlowTimings))
                PerfMonitor::Instance().SetConsoleLoggingEnabled(logSlowTimings);

            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                ImGui::SetTooltip("Off by default. Timing events are still captured in Performance and support reports.");

            consoleFilter.Draw("Filter", 260.0f);
            ImGui::SameLine();

            if (ImGui::Button("Clear Console"))
            {
                LOGS.clearLog();
                displayMessages.clear();
            }

            ImGui::Text("%zu info  |  %zu notices  |  %zu warnings  |  %zu errors  |  %zu retained", infoCount, noticeCount, warnCount, errorCount,
                        displayMessages.size());

            const std::string logPath = LOGS.getErrorLogPath().string();
            ImGui::TextDisabled("Saved automatically: %s", logPath.empty() ? "<log path unavailable>" : logPath.c_str());

            ImGui::Separator();

            if (ImGui::BeginTable("DebugTable", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV, ImVec2(0.0f, 0.0f)))
            {
                ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                ImGui::TableSetupColumn("Level", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                ImGui::TableSetupColumn("Message", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();

                for (const Message& message : displayMessages)
                {
                    bool visible = false;
                    ImVec4 colour{};

                    switch (message.level)
                    {
                    case MessageLevel::INFO:
                        visible = showInfo;
                        colour = ImVec4(0.88f, 0.90f, 0.94f, 1.0f);
                        break;
                    case MessageLevel::NOTICE:
                        visible = showNotice;
                        if (message.noticeColour == NoticeColour::RED)
                            colour = ImVec4(1.0f, 0.22f, 0.26f, 1.0f);
                        else if (message.noticeColour == NoticeColour::GREEN)
                            colour = ImVec4(0.29f, 0.87f, 0.50f, 1.0f);
                        else
                            colour = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
                        break;
                    case MessageLevel::WARN:
                        visible = showWarn;
                        colour = ImVec4(1.0f, 0.75f, 0.20f, 1.0f);
                        break;
                    case MessageLevel::ERR:
                        visible = showError;
                        colour = ImVec4(1.0f, 0.32f, 0.32f, 1.0f);
                        break;
                    }

                    if (!visible || !consoleFilter.PassFilter(message.text.c_str()))
                        continue;

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::Text("%.2fs", message.timestamp);

                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextColored(colour, "%s", messageLevelToString(message.level).c_str());

                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextColored(colour, "%s", message.text.c_str());
                }

                if (autoScroll && !pauseConsole)
                    ImGui::SetScrollHereY(1.0f);

                ImGui::EndTable();
            }
        }
        if (activePage == DebugPage::Performance)
        {
            static bool freezeRecent = false;
            static bool newestFirst = true;
            static std::vector<PerfSample> recentSamples;
            static std::vector<PerfMetricSnapshot> topTasks;
            static std::vector<PerfMetricSnapshot> topDma;
            static MemoryTrafficStats traffic{};
            static DxFuserPerformanceSnapshot fuserPerformance{};
            static PlayerSnapshotTelemetry playerTelemetry{};
            static CameraManagerSnapshot cameraProjection;
            static double cameraAgeMs = -1.0;
            static auto lastRefresh = std::chrono::steady_clock::time_point{};

            const auto now = std::chrono::steady_clock::now();

            if (lastRefresh == std::chrono::steady_clock::time_point{} || now - lastRefresh >= std::chrono::milliseconds(250))
            {
                topTasks = PerfMonitor::Instance().GetTopMetrics("task.", 5);
                topDma = PerfMonitor::Instance().GetTopMetrics("dma.", 5);
                traffic = mem.GetTrafficStats();
                fuserPerformance = g_DxWindow.GetPerformanceSnapshot();
                playerTelemetry = registeredPlayers.getSnapshotTelemetry();
                cameraProjection = cameraManagerTest.snapshot();

                cameraAgeMs = -1.0;
                if (cameraProjection && cameraProjection->publishedAt != std::chrono::steady_clock::time_point{})
                {
                    cameraAgeMs = std::chrono::duration<double, std::milli>(now - cameraProjection->publishedAt).count();
                }

                if (!freezeRecent)
                    recentSamples = PerfMonitor::Instance().GetRecent();

                lastRefresh = now;
            }

            const bool schedulerRunning = appGlobals::runThreads.load(std::memory_order_acquire);
            const bool dmaReady = mem.IsDmaOperational();
            const double peakMs = PerfMonitor::Instance().GetPeakMs();
            const std::string peakName = PerfMonitor::Instance().GetPeakName();
            const std::string peakDetail = PerfMonitor::Instance().GetPeakDetail();

            ImGui::TextColored(schedulerRunning ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.55f, 0.25f, 1.0f), "Scheduler: %s",
                               schedulerRunning ? "RUNNING" : "IDLE");

            ImGui::SameLine();
            ImGui::TextColored(dmaReady ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "DMA: %s", dmaReady ? "READY" : "NOT READY");

            ImGui::SameLine();
            ImGui::Text("Read %.0f ops/s | %.0f requests/s | %s", traffic.readOperationsPerSecond, traffic.readRequestsPerSecond,
                        formatDataRate(static_cast<std::size_t>(traffic.readBytesRequestedPerSecond)).c_str());

            ImGui::Text("Peak: %.1f ms%s%s", peakMs, peakName.empty() ? "" : " | ", peakName.empty() ? "" : peakName.c_str());

            if (!peakDetail.empty())
            {
                ImGui::SameLine();
                ImGui::TextDisabled("(%s)", peakDetail.c_str());
            }

            if (ImGui::Button("Reset performance history"))
            {
                PerfMonitor::Instance().ResetStatistics();
                g_DxWindow.ResetPerformanceStatistics();
                topTasks.clear();
                topDma.clear();
                recentSamples.clear();
            }

            ImGui::SameLine();

            if (ImGui::Button("Reset DMA counters"))
            {
                mem.ResetTrafficStats();
                traffic = {};
            }

            auto taskBudget = [](std::string_view name) -> double
            {
                if (name == "task.cameraTask")
                    return globals::taskCamera;
                if (name == "task.fireportTask")
                    return globals::taskFireport;
                if (name == "task.readOnlyAim")
                    return globals::taskAim;
                if (name == "task.keyManager")
                    return globals::taskKeyManager;
                if (name == "task.playersTask")
                    return globals::taskPlayers;
                if (name == "task.playerBoneTask")
                    return globals::taskPlayerPositions;
                if (name == "task.raidMonitor")
                    return globals::taskRaidMonitor;
                if (name == "task.ExplosiveManagerTask")
                    return globals::taskGrenades;
                if (name == "task.TripwireManagerTask")
                    return globals::taskTripWire;
                if (name == "task.exfilTask")
                    return globals::taskExfil;
                if (name == "task.lootTask")
                    return globals::taskLoot;
                if (name == "task.PlayerEquipmentTask")
                    return globals::taskPlayersEquipment;
                if (name == "task.PlayerMetadataTask")
                    return globals::taskPlayerMetadata;
                if (name == "task.questTask")
                    return globals::taskQuest;
                if (name == "task.wishManagerTask")
                    return globals::taskWishManager;

                return 0.0;
            };

            ImGui::Spacing();
            ImGui::SeparatorText("Fuser Frame Pipeline");

            ImGui::Text("Fuser: %s | %.1f FPS | %zu commands | %llu dropped", g_DxWindow.IsRunning() ? "RUNNING" : "STOPPED", fuserPerformance.presentedFPS,
                        fuserPerformance.commandCount, static_cast<unsigned long long>(fuserPerformance.droppedCommandCount));

            if (ImGui::BeginTable("FuserPipelineTimings", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("Stage");
                ImGui::TableSetupColumn("Last", 0, 0.7f);
                ImGui::TableSetupColumn("Rolling", 0, 0.7f);
                ImGui::TableSetupColumn("Peak", 0, 0.7f);
                ImGui::TableHeadersRow();

                const auto drawTimingRow = [](const char* label, const DxTimingSnapshot& timing)
                {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(label);
                    ImGui::TableSetColumnIndex(1);
                    ImGui::Text("%.2f ms", timing.lastMs);
                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%.2f ms", timing.averageMs);
                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%.2f ms", timing.peakMs);
                };

                drawTimingRow("Frame interval", fuserPerformance.frameInterval);
                drawTimingRow("Build draw list", fuserPerformance.build);
                drawTimingRow("Direct2D draw", fuserPerformance.draw);
                drawTimingRow("Swap-chain present", fuserPerformance.present);

                ImGui::EndTable();
            }

            ImGui::Spacing();
            ImGui::SeparatorText("Fuser Data Freshness");

            const auto freshnessColour = [](double ageMs, double targetMs)
            {
                if (ageMs < 0.0)
                    return ImVec4(0.60f, 0.62f, 0.68f, 1.0f);
                if (ageMs <= targetMs * 2.0)
                    return ImVec4(0.35f, 0.90f, 0.45f, 1.0f);
                if (ageMs <= targetMs * 4.0)
                    return ImVec4(1.0f, 0.72f, 0.20f, 1.0f);
                return ImVec4(1.0f, 0.30f, 0.30f, 1.0f);
            };

            ImGui::TextColored(cameraProjection && cameraProjection->valid ? freshnessColour(cameraAgeMs, globals::taskCamera)
                                                                           : ImVec4(1.0f, 0.30f, 0.30f, 1.0f),
                               "Camera (%s): %.1f ms old | v%llu | busy skips %llu", cameraProjection && cameraProjection->valid ? "VALID" : "INVALID",
                               cameraAgeMs, static_cast<unsigned long long>(cameraProjection ? cameraProjection->version : 0),
                               static_cast<unsigned long long>(cameraProjection ? cameraProjection->busyReadSkips : 0));

            ImGui::TextColored(freshnessColour(playerTelemetry.motionAgeMs, globals::taskPlayerPositions),
                               "Player motion: %.1f ms old | rolling %.1f ms | v%llu | %zu players", playerTelemetry.motionAgeMs,
                               playerTelemetry.averageMotionIntervalMs, static_cast<unsigned long long>(playerTelemetry.motionVersion),
                               playerTelemetry.playerCount);

            ImGui::TextDisabled("Smooth test scene + stale motion means the data feed is limiting; a high Present time usually means VSync/refresh pacing.");

            ImGui::Spacing();
            ImGui::SeparatorText("Top 5 Scheduled Tasks");

            if (topTasks.empty())
            {
                ImGui::TextDisabled("No task samples yet. Enter a raid to populate timings.");
            }
            else if (ImGui::BeginTable("TopTaskTimings", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("Task");
                ImGui::TableSetupColumn("Last", 0, 0.7f);
                ImGui::TableSetupColumn("Rolling", 0, 0.7f);
                ImGui::TableSetupColumn("Peak", 0, 0.7f);
                ImGui::TableSetupColumn("Budget", 0, 0.7f);
                ImGui::TableSetupColumn("Load", 0, 0.7f);
                ImGui::TableHeadersRow();

                for (const PerfMetricSnapshot& metric : topTasks)
                {
                    std::string_view displayName(metric.name);

                    if (displayName.starts_with("task."))
                        displayName.remove_prefix(5);

                    const double budget = taskBudget(metric.name);
                    const double loadPercent = budget > 0.0 ? (metric.averageMs / budget) * 100.0 : 0.0;

                    ImVec4 loadColour(0.35f, 0.90f, 0.45f, 1.0f);

                    if (loadPercent >= 100.0)
                        loadColour = ImVec4(1.0f, 0.30f, 0.30f, 1.0f);
                    else if (loadPercent >= 60.0)
                        loadColour = ImVec4(1.0f, 0.72f, 0.20f, 1.0f);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(displayName.data(), displayName.data() + displayName.size());

                    ImGui::TableSetColumnIndex(1);
                    ImGui::Text("%.2f ms", metric.lastMs);

                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%.2f ms", metric.averageMs);

                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%.2f ms", metric.peakMs);

                    ImGui::TableSetColumnIndex(4);
                    ImGui::Text(budget > 0.0 ? "%.1f ms" : "-", budget);

                    ImGui::TableSetColumnIndex(5);
                    ImGui::TextColored(loadColour, budget > 0.0 ? "%.0f%%" : "-", loadPercent);
                }

                ImGui::EndTable();
            }

            ImGui::TextDisabled("Rolling is an exponential average. Load compares task runtime with its configured interval.");

            ImGui::Spacing();
            ImGui::SeparatorText("DMA Contention and Execution");

            if (topDma.empty())
            {
                ImGui::TextDisabled("No DMA timing samples yet.");
            }
            else if (ImGui::BeginTable("TopDmaTimings", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("Operation");
                ImGui::TableSetupColumn("Last", 0, 0.7f);
                ImGui::TableSetupColumn("Rolling", 0, 0.7f);
                ImGui::TableSetupColumn("Peak", 0, 0.7f);
                ImGui::TableHeadersRow();

                for (const PerfMetricSnapshot& metric : topDma)
                {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(metric.name.c_str());

                    if (!metric.detail.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                    {
                        ImGui::SetTooltip("%s", metric.detail.c_str());
                    }

                    ImGui::TableSetColumnIndex(1);
                    ImGui::Text("%.2f ms", metric.lastMs);
                    ImGui::TableSetColumnIndex(2);
                    ImGui::Text("%.2f ms", metric.averageMs);
                    ImGui::TableSetColumnIndex(3);
                    ImGui::Text("%.2f ms", metric.peakMs);
                }

                ImGui::EndTable();
            }

            ImGui::TextDisabled("dma.lock_wait is scheduler contention; dma.execute is device/VMM time.");

            if (ImGui::CollapsingHeader("Recent timing events"))
            {
                ImGui::Checkbox("Freeze", &freezeRecent);
                ImGui::SameLine();
                ImGui::Checkbox("Newest first", &newestFirst);

                if (ImGui::BeginTable("RecentPerfEvents", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV,
                                      ImVec2(0.0f, 220.0f)))
                {
                    ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                    ImGui::TableSetupColumn("ms", ImGuiTableColumnFlags_WidthFixed, 65.0f);
                    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthFixed, 190.0f);
                    ImGui::TableSetupColumn("Detail", ImGuiTableColumnFlags_WidthStretch);
                    ImGui::TableHeadersRow();

                    auto drawSample = [](const PerfSample& sample)
                    {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%.1fs", sample.timestampSec);
                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%.2f", sample.durationMs);
                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextUnformatted(sample.name.c_str());
                        ImGui::TableSetColumnIndex(3);
                        ImGui::TextUnformatted(sample.detail.c_str());
                    };

                    if (newestFirst)
                    {
                        for (auto sample = recentSamples.rbegin(); sample != recentSamples.rend(); ++sample)
                        {
                            drawSample(*sample);
                        }
                    }
                    else
                    {
                        for (const PerfSample& sample : recentSamples)
                            drawSample(sample);
                    }

                    ImGui::EndTable();
                }
            }
        }
        if (activePage == DebugPage::Memory)
        {
            if (ImGui::BeginTabBar("##Tabsmemory", ImGuiTabBarFlags_FittingPolicyResizeDown))
            {
                if (ImGui::BeginTabItem("Overview"))
                {
                    static MemoryConnectionStats connection{};
                    static MemoryTrafficStats traffic{};
                    static TarkovPointerSnapshot tarkovPointers{};
                    static auto lastStatsRefresh = std::chrono::steady_clock::time_point{};

                    const auto now = std::chrono::steady_clock::now();

                    if (lastStatsRefresh == std::chrono::steady_clock::time_point{} || now - lastStatsRefresh >= std::chrono::milliseconds(500))
                    {
                        connection = mem.GetConnectionStats();
                        traffic = mem.GetTrafficStats();
                        mem.RefreshTarkovPointerSnapshot();
                        tarkovPointers = mem.GetTarkovPointerSnapshot();
                        lastStatsRefresh = now;
                    }

                    const bool dmaReady = mem.IsDmaOperational();
                    const bool worldReady = Utils::valid_pointer(mainGame.gameWorld) && Utils::valid_pointer(mainGame.localGameWorld);
                    const PlayerLocalStateSnapshot localState = registeredPlayers.getLocalStateSnapshot();
                    const bool localReady = Utils::valid_pointer(localState->instance);
                    const bool schedulerRunning = appGlobals::runThreads.load(std::memory_order_acquire);
                    const PlayerSnapshot playerSnapshot = registeredPlayers.getCacheSnapshot();
                    const PlayerRosterStatus rosterStatus = registeredPlayers.getRosterStatus();

                    ImGui::SeparatorText("Health");

                    ImGui::TextColored(dmaReady ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "DMA %s",
                                       dmaReady ? "READY" : "NOT READY");

                    ImGui::SameLine();
                    ImGui::TextColored(worldReady ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.55f, 0.25f, 1.0f), "| World %s",
                                       worldReady ? "READY" : "WAITING");

                    ImGui::SameLine();
                    ImGui::TextColored(localReady ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.55f, 0.25f, 1.0f), "| Local %s",
                                       localReady ? "READY" : "WAITING");

                    ImGui::SameLine();
                    ImGui::TextColored(schedulerRunning ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.70f, 0.70f, 0.70f, 1.0f), "| Workers %s",
                                       schedulerRunning ? "RUNNING" : "IDLE");

                    ImGui::SeparatorText("Target");

                    ImGui::Text("%s | PID %u | Base 0x%016llX | %s", connection.processName.empty() ? "<no process>" : connection.processName.c_str(),
                                connection.processId, static_cast<unsigned long long>(connection.targetBaseAddress),
                                mainGame.selectedLocation.empty() ? "no map" : mainGame.selectedLocation.c_str());

                    ImGui::Text("Registered: %zu | Registered cached: %zu | Total cached: %zu", rosterStatus.registeredCount,
                                rosterStatus.cachedRegisteredCount, playerSnapshot->size());

                    if (ImGui::CollapsingHeader("Preloaded module and Unity pointers"))
                    {
                        DebugTextPtr("UnityPlayer.dll base", tarkovPointers.unityPlayerBase);
                        DebugTextPtr("GameAssembly.dll base", tarkovPointers.gameAssemblyBase);
                        DebugTextPtr("GameObjectManager slot", tarkovPointers.gameObjectManagerSlot);
                        ImGui::Text("GameObjectManager offset: 0x%llX",
                                    static_cast<unsigned long long>(tarkovPointers.gameObjectManagerSlot >= tarkovPointers.unityPlayerBase
                                                                        ? tarkovPointers.gameObjectManagerSlot - tarkovPointers.unityPlayerBase
                                                                        : 0));
                        DebugTextPtr("GameObjectManager", tarkovPointers.gameObjectManager);
                        ImGui::Text("GOM resolution: %s", tarkovPointers.gameObjectManagerResolvedBySignature  ? "connection signature fallback"
                                                          : tarkovPointers.gameObjectManagerSignatureAttempted ? "fixed offset; fallback did not resolve"
                                                                                                               : "fixed UnityPlayer offset");

                        if (ImGui::Button("Refresh GameObjectManager"))
                        {
                            mem.RefreshTarkovPointerSnapshot();
                            tarkovPointers = mem.GetTarkovPointerSnapshot();
                        }
                        ImGui::SameLine();
                        if (ImGui::Button("Rescan GOM slot"))
                        {
                            mem.PreloadTarkovPointerSnapshot();
                            tarkovPointers = mem.GetTarkovPointerSnapshot();
                        }

                        ImGui::TextDisabled("Module bases are captured at target attach; "
                                            "the GOM value is reread from its cached "
                                            "UnityPlayer slot.");
                    }

                    ImGui::SeparatorText("DMA Traffic");

                    ImGui::Text("Reads: %.0f ops/s | %.0f requests/s | %s", traffic.readOperationsPerSecond, traffic.readRequestsPerSecond,
                                formatDataRate(static_cast<std::size_t>(traffic.readBytesRequestedPerSecond)).c_str());

                    ImGui::Text("Failures: %llu read | %llu scatter clear", static_cast<unsigned long long>(traffic.readFailures),
                                static_cast<unsigned long long>(traffic.scatterClearFailures));

                    ImGui::Text("Scatter handles: %llu initialized | %llu reused", static_cast<unsigned long long>(traffic.scatterHandleInitializations),
                                static_cast<unsigned long long>(traffic.scatterHandleReuses));

                    if (ImGui::Button("Reset DMA counters"))
                    {
                        mem.ResetTrafficStats();
                        traffic = {};
                    }

                    if (ImGui::CollapsingHeader("World pointers and state"))
                    {
                        DebugTextPtr("Game Object Manager", mainGame.gameObjectManager);
                        DebugTextPtr("Game World", mainGame.gameWorld);
                        DebugTextPtr("Local Game World", mainGame.localGameWorld);
                        DebugTextPtr("Registered Players", mainGame.registeredPlayers);
                        DebugTextPtr("Registered Player List", mainGame.registeredPlayersList);

                        ImGui::Text("Online raid: %s | Radar: %s | Tasks: %s", mainGame.onlineRaid ? "YES" : "NO",
                                    appGlobals::runRadar.load(std::memory_order_acquire) ? "RUNNING" : "STOPPED", schedulerRunning ? "RUNNING" : "STOPPED");
                    }

                    if (ImGui::CollapsingHeader("Connection and hardware details"))
                    {
                        ImGui::Text("VMM handle: 0x%016llX | %s", static_cast<unsigned long long>(connection.vmmHandleAddress),
                                    connection.vmmHandleValid ? "VALID" : "INVALID");

                        ImGui::Text("Libraries: VMM %s | LeechCore %s | FTD3XX %s", connection.vmmLibraryLoaded ? "OK" : "MISSING",
                                    connection.leechCoreLibraryLoaded ? "OK" : "MISSING", connection.ftd3xxLibraryLoaded ? "OK" : "MISSING");

                        ImGui::Text("Target size: %llu bytes", static_cast<unsigned long long>(connection.targetBaseSize));

                        if (connection.fpgaInfoAvailable)
                        {
                            ImGui::Text("FPGA 0x%llX | Device 0x%llX | Firmware %llu.%llu", static_cast<unsigned long long>(connection.fpgaId),
                                        static_cast<unsigned long long>(connection.deviceId), static_cast<unsigned long long>(connection.firmwareMajor),
                                        static_cast<unsigned long long>(connection.firmwareMinor));
                        }
                        else
                        {
                            ImGui::TextDisabled("FPGA details unavailable.");
                        }

                        if (connection.cacheInfoAvailable)
                        {
                            ImGui::Text("Cache ticks: process %llu/%llu | read %llu | TLB %llu",
                                        static_cast<unsigned long long>(connection.processCachePartialTicks),
                                        static_cast<unsigned long long>(connection.processCacheTotalTicks),
                                        static_cast<unsigned long long>(connection.readCacheTicks), static_cast<unsigned long long>(connection.tlbCacheTicks));
                        }
                    }

                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Local"))
                {
                    const PlayerSnapshot snapshot = registeredPlayers.getCacheSnapshot();
                    const PlayerLocalStateSnapshot localState = registeredPlayers.getLocalStateSnapshot();
                    const Player* localPlayer = nullptr;

                    for (const Player& player : *snapshot)
                    {
                        if (player.isLocal || (Utils::valid_pointer(localState->instance) && player.instance == localState->instance))
                        {
                            localPlayer = &player;
                            break;
                        }
                    }

                    const bool localPointerReady = Utils::valid_pointer(localState->instance);
                    const bool handsReady = Utils::valid_pointer(localState->handsController);

                    ImGui::SeparatorText("Status");

                    ImGui::TextColored(localPointerReady ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "Player pointer: %s",
                                       localPointerReady ? "READY" : "MISSING");

                    ImGui::SameLine();
                    ImGui::TextColored(handsReady ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.55f, 0.25f, 1.0f), "| Hands: %s",
                                       handsReady ? "READY" : "WAITING");

                    ImGui::SameLine();
                    ImGui::Text("| Scoped: %s", localState->isScoped ? "YES" : "NO");

                    if (localPlayer)
                    {
                        ImGui::SeparatorText("Published Player State");

                        ImGui::Text("%s | %s | Group %s", localPlayer->name.empty() ? "Local Player" : localPlayer->name.c_str(),
                                    localPlayer->side.empty() ? "unknown side" : localPlayer->side.c_str(),
                                    localPlayer->groupId.empty() ? "-" : localPlayer->groupId.c_str());

                        ImGui::Text("Position: %.2f, %.2f, %.2f", localPlayer->location.x, localPlayer->location.y, localPlayer->location.z);

                        ImGui::Text("Rotation: %.2f, %.2f | Health tag: %d", localPlayer->rotation.x, localPlayer->rotation.y, localPlayer->healthETAG);

                        ImGui::Text("Hands: %s | Ammo: %s (%d/%d)",
                                    localPlayer->observedHandsInfo.itemName.empty() ? "-" : localPlayer->observedHandsInfo.itemName.c_str(),
                                    localPlayer->observedHandsInfo.ammoName.empty() ? "-" : localPlayer->observedHandsInfo.ammoName.c_str(),
                                    localPlayer->observedHandsInfo.chamberCount, localPlayer->observedHandsInfo.magazineCount);
                    }
                    else
                    {
                        ImGui::TextDisabled("The local player has not been published to the player snapshot yet.");
                    }

                    if (ImGui::CollapsingHeader("MainGame local values", ImGuiTreeNodeFlags_DefaultOpen))
                    {
                        const PlayerLocalStateSnapshot localState = registeredPlayers.getLocalStateSnapshot();
                        ImGui::Text("Position: %.3f, %.3f, %.3f", localState->location.x, localState->location.y, localState->location.z);

                        ImGui::Text("Rotation: %.3f, %.3f", localState->rotation.x, localState->rotation.y);

                        ImGui::Text("Group: %s | Savage: %s | Scoped: %s", localState->groupId.empty() ? "-" : localState->groupId.c_str(),
                                    localState->isSavage ? "YES" : "NO", localState->isScoped ? "YES" : "NO");
                    }

                    if (ImGui::CollapsingHeader("Pointers"))
                    {
                        DebugTextPtr("Local Player", localState->instance);
                        DebugTextPtr("Local Hands", localState->handsController);
                        DebugTextPtr("Local PWA", mainGame.localPlayerPWA);
                        DebugTextPtr("Local Profile", localState->profile);

                        if (localPlayer)
                        {
                            ImGui::Separator();
                            DebugTextPtr("Movement Context", localPlayer->P_MovementContext);
                            DebugTextPtr("Rotation Address", localPlayer->P_RotationAddress);
                            DebugTextPtr("Hands Controller Address", localPlayer->P_HandsControllerAddr);
                            DebugTextPtr("Bone Matrix", localPlayer->playerBoneMatrixPtr);
                        }
                    }

                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Players"))
                {
                    const PlayerSnapshot cacheSnapshot = registeredPlayers.getCacheSnapshot();
                    const PlayerCollection& cache = *cacheSnapshot;

                    static ImGuiTextFilter playerFilter;
                    static bool showDead = true;
                    static bool showAi = true;
                    static bool showPlayers = true;
                    static bool showBtr = true;
                    static bool onlyMissingBones = false;
                    static uint64_t selectedInstance = 0;

                    auto IsValidPtr = [](uint64_t value) -> bool { return Utils::valid_pointer(value); };

                    auto GetPlayerType = [](const Player& player) -> const char*
                    {
                        if (player.isBTR)
                            return "BTR";

                        if (player.isLocal)
                            return "LOCAL";

                        if (player.isBoss)
                            return "BOSS";

                        if (player.isPlayerScav)
                            return "P-SCAV";

                        if (player.isAi)
                            return "AI";

                        if (player.isPlayer)
                            return "PMC";

                        return "UNKNOWN";
                    };

                    auto GetStateText = [](const Player& player) -> const char*
                    {
                        if (!Utils::valid_pointer(player.instance))
                            return "INVALID";

                        if (player.hasExfiled)
                            return "EXFIL";

                        if (player.isDead)
                            return "DEAD";

                        return "LIVE";
                    };

                    auto GetStateColour = [](const Player& player) -> ImVec4
                    {
                        if (!Utils::valid_pointer(player.instance))
                            return ImVec4(0.85f, 0.25f, 0.25f, 1.0f);

                        if (player.hasExfiled)
                            return ImVec4(0.85f, 0.65f, 0.20f, 1.0f);

                        if (player.isDead)
                            return ImVec4(0.75f, 0.30f, 0.30f, 1.0f);

                        if (player.isLocal)
                            return ImVec4(0.25f, 0.75f, 1.0f, 1.0f);

                        if (player.isBTR)
                            return ImVec4(1.0f, 0.55f, 0.15f, 1.0f);

                        return ImVec4(0.35f, 0.90f, 0.45f, 1.0f);
                    };

                    auto BonePtrAt = [&](const Player& player, boneListIndexes index) -> uint64_t
                    {
                        const size_t slot = static_cast<size_t>(index);

                        if (slot >= player.bonePtrs.size())
                            return 0;

                        return player.bonePtrs[slot];
                    };

                    auto BonePositionAt = [&](const Player& player, boneListIndexes index) -> glm::vec3
                    {
                        const size_t slot = static_cast<size_t>(index);

                        if (slot >= player.bonePositions.size())
                            return glm::vec3(0.0f);

                        return player.bonePositions[slot];
                    };

                    auto CountValidBonePtrs = [&](const Player& player) -> size_t
                    {
                        size_t count = 0;

                        for (const uint64_t ptr : player.bonePtrs)
                        {
                            if (IsValidPtr(ptr))
                                ++count;
                        }

                        return count;
                    };

                    auto HasMinimalBones = [&](const Player& player) -> bool
                    {
                        return IsValidPtr(BonePtrAt(player, boneListIndexes::Base)) && IsValidPtr(BonePtrAt(player, boneListIndexes::LFoot)) &&
                               IsValidPtr(BonePtrAt(player, boneListIndexes::RFoot));
                    };

                    auto DrawPointerLine = [&](const char* label, uint64_t pointer)
                    {
                        const bool valid = IsValidPtr(pointer);

                        ImGui::TextUnformatted(label);
                        ImGui::SameLine(210.0f);

                        ImGui::TextColored(valid ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.30f, 0.30f, 1.0f), "0x%016llX",
                                           static_cast<unsigned long long>(pointer));
                    };

                    auto DrawPlayerTooltip = [&](const Player& player)
                    {
                        ImGui::BeginTooltip();

                        ImGui::Text("%s | %s", player.name.empty() ? "Unnamed" : player.name.c_str(), GetPlayerType(player));

                        ImGui::Separator();

                        ImGui::Text("Instance: 0x%016llX", static_cast<unsigned long long>(player.instance));

                        ImGui::Text("Distance: %dm", player.distance);

                        ImGui::Text("Location: %.2f, %.2f, %.2f", player.location.x, player.location.y, player.location.z);

                        ImGui::Text("Rotation Raw: %.2f, %.2f", player.rotationRAW.x, player.rotationRAW.y);

                        ImGui::Text("Rotation Fixed: %.2f, %.2f", player.rotation.x, player.rotation.y);

                        ImGui::Separator();
                        ImGui::TextUnformatted("Pointers");

                        DrawPointerLine("Bone Matrix", player.playerBoneMatrixPtr);

                        DrawPointerLine("Observed Controller", player.P_ObservedPlayerController);

                        DrawPointerLine("Observed Health", player.P_ObservedHealthController);

                        DrawPointerLine("Movement Context", player.P_MovementContext);

                        DrawPointerLine("Rotation Address", player.P_RotationAddress);

                        DrawPointerLine("Inventory Controller Addr", player.P_InventoryControllerAddr);

                        DrawPointerLine("Hands Controller Addr", player.P_HandsControllerAddr);

                        DrawPointerLine("Hands Controller", player.P_HandsController);

                        DrawPointerLine("Profile", player.P_Profile);

                        DrawPointerLine("PWA", player.P_PWA);

                        DrawPointerLine("Corpse Address", player.P_CorpseAddr);

                        DrawPointerLine("Corpse Class", player.P_CorpseClass);

                        ImGui::Separator();
                        ImGui::TextUnformatted("Bone Cache");

                        ImGui::Text("Pointers: %zu / %zu", CountValidBonePtrs(player), player.bonePtrs.size());

                        ImGui::Text("Need Resolve: %s", player.bonePointersNeedResolve ? "YES" : "NO");

                        ImGui::Text("Minimal Bones: %s", HasMinimalBones(player) ? "READY" : "MISSING");

                        DrawPointerLine("Base", BonePtrAt(player, boneListIndexes::Base));

                        DrawPointerLine("LFoot", BonePtrAt(player, boneListIndexes::LFoot));

                        DrawPointerLine("RFoot", BonePtrAt(player, boneListIndexes::RFoot));

                        ImGui::EndTooltip();
                    };

                    size_t localCount = 0;
                    size_t pmcCount = 0;
                    size_t aiCount = 0;
                    size_t bossCount = 0;
                    size_t scavCount = 0;
                    size_t deadCount = 0;
                    size_t btrCount = 0;
                    size_t missingBonesCount = 0;
                    size_t equipmentReadyCount = 0;

                    for (const Player& player : cache)
                    {
                        if (player.isLocal)
                            ++localCount;

                        if (player.isPlayer && !player.isPlayerScav && !player.isAi)
                        {
                            ++pmcCount;
                        }

                        if (player.isAi)
                            ++aiCount;

                        if (player.isBoss)
                            ++bossCount;

                        if (player.isPlayerScav)
                            ++scavCount;

                        if (player.isDead)
                            ++deadCount;

                        if (player.isBTR)
                            ++btrCount;

                        if (!player.isBTR && !HasMinimalBones(player))
                        {
                            ++missingBonesCount;
                        }

                        if (player.equipInited)
                            ++equipmentReadyCount;
                    }

                    ImGui::Text("Cached Players: %zu", cache.size());

                    ImGui::SameLine();
                    ImGui::TextDisabled("|");

                    ImGui::SameLine();
                    ImGui::Text("Local: %zu", localCount);

                    ImGui::SameLine();
                    ImGui::Text("PMC: %zu", pmcCount);

                    ImGui::SameLine();
                    ImGui::Text("AI: %zu", aiCount);

                    ImGui::SameLine();
                    ImGui::Text("Boss: %zu", bossCount);

                    ImGui::SameLine();
                    ImGui::Text("PScav: %zu", scavCount);

                    ImGui::SameLine();
                    ImGui::Text("Dead: %zu", deadCount);

                    ImGui::SameLine();
                    ImGui::Text("BTR: %zu", btrCount);

                    ImGui::Separator();

                    playerFilter.Draw("Search", 260.0f);

                    ImGui::SameLine();
                    ImGui::Checkbox("Show Dead", &showDead);

                    ImGui::SameLine();
                    ImGui::Checkbox("Show AI", &showAi);

                    ImGui::SameLine();
                    ImGui::Checkbox("Show PMC/PScav", &showPlayers);

                    ImGui::SameLine();
                    ImGui::Checkbox("Show BTR", &showBtr);

                    ImGui::SameLine();
                    ImGui::Checkbox("Only Missing Bones", &onlyMissingBones);

                    ImGui::TextDisabled("Equipment Ready: %zu | Missing Base/LFoot/RFoot: %zu", equipmentReadyCount, missingBonesCount);

                    ImGui::Separator();

                    const ImGuiTableFlags tableFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_Resizable |
                                                       ImGuiTableFlags_Reorderable | ImGuiTableFlags_Hideable | ImGuiTableFlags_ScrollY |
                                                       ImGuiTableFlags_SizingStretchProp;

                    if (ImGui::BeginTable("##PlayerTable", 10, tableFlags, ImVec2(0.0f, 390.0f)))
                    {
                        ImGui::TableSetupScrollFreeze(0, 1);

                        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, 70.0f);

                        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 62.0f);

                        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 1.40f);

                        ImGui::TableSetupColumn("Distance", ImGuiTableColumnFlags_WidthFixed, 70.0f);

                        ImGui::TableSetupColumn("Position", ImGuiTableColumnFlags_WidthStretch, 1.20f);

                        ImGui::TableSetupColumn("Rotation", ImGuiTableColumnFlags_WidthFixed, 95.0f);

                        ImGui::TableSetupColumn("Health", ImGuiTableColumnFlags_WidthFixed, 62.0f);

                        ImGui::TableSetupColumn("Equipment", ImGuiTableColumnFlags_WidthStretch, 1.00f);

                        ImGui::TableSetupColumn("Bones", ImGuiTableColumnFlags_WidthFixed, 88.0f);

                        ImGui::TableSetupColumn("Group", ImGuiTableColumnFlags_WidthStretch, 0.90f);

                        ImGui::TableHeadersRow();

                        ImGuiListClipper clipper;
                        clipper.Begin(static_cast<int>(cache.size()));

                        while (clipper.Step())
                        {
                            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
                            {
                                const Player& player = cache[static_cast<size_t>(i)];

                                if (!showDead && (player.isDead || player.hasExfiled))
                                {
                                    continue;
                                }

                                if (!showAi && player.isAi && !player.isBTR)
                                {
                                    continue;
                                }

                                if (!showPlayers && (player.isPlayer || player.isPlayerScav || player.isLocal))
                                {
                                    continue;
                                }

                                if (!showBtr && player.isBTR)
                                    continue;

                                if (onlyMissingBones && HasMinimalBones(player))
                                {
                                    continue;
                                }

                                std::string searchText;

                                searchText.reserve(player.name.size() + player.className.size() + player.groupId.size() + 64);

                                searchText += player.name;
                                searchText += " ";
                                searchText += player.className;
                                searchText += " ";
                                searchText += player.groupId;
                                searchText += " ";
                                searchText += GetPlayerType(player);

                                if (!playerFilter.PassFilter(searchText.c_str()))
                                {
                                    continue;
                                }

                                ImGui::PushID(static_cast<int>(player.instance & 0x7FFFFFFF));

                                ImGui::TableNextRow(ImGuiTableRowFlags_None, 24.0f);

                                ImGui::TableSetColumnIndex(0);

                                const bool isSelected = selectedInstance == player.instance;

                                ImGui::PushStyleColor(ImGuiCol_Text, GetStateColour(player));

                                if (ImGui::Selectable(GetStateText(player), isSelected, ImGuiSelectableFlags_None, ImVec2(0.0f, 0.0f)))
                                {
                                    selectedInstance = player.instance;
                                }

                                ImGui::PopStyleColor();

                                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                                {
                                    DrawPlayerTooltip(player);
                                }

                                ImGui::TableSetColumnIndex(1);

                                ImGui::TextUnformatted(GetPlayerType(player));

                                ImGui::TableSetColumnIndex(2);

                                const char* displayName = player.name.empty() ? "<unnamed>" : player.name.c_str();

                                ImGui::TextUnformatted(displayName);

                                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                                {
                                    DrawPlayerTooltip(player);
                                }

                                ImGui::TableSetColumnIndex(3);

                                ImGui::Text("%dm", player.distance);

                                ImGui::TableSetColumnIndex(4);

                                ImGui::Text("%.1f / %.1f / %.1f", player.location.x, player.location.y, player.location.z);

                                ImGui::TableSetColumnIndex(5);

                                ImGui::Text("%.1f / %.1f", player.rotation.x, player.rotation.y);

                                ImGui::TableSetColumnIndex(6);

                                ImGui::Text("%d", player.healthETAG);

                                ImGui::TableSetColumnIndex(7);

                                if (!player.equipInited)
                                {
                                    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.20f, 1.0f), "INIT");
                                }
                                else
                                {
                                    ImGui::Text("%zu slots | %d", player._slots.size(), player.playerValue);
                                }

                                ImGui::TableSetColumnIndex(8);

                                const size_t validBones = CountValidBonePtrs(player);

                                const bool minimalBones = HasMinimalBones(player);

                                ImGui::TextColored(minimalBones ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "%zu/%zu%s",
                                                   validBones, player.bonePtrs.size(), player.bonePointersNeedResolve ? " *" : "");

                                ImGui::TableSetColumnIndex(9);

                                if (player.groupId.empty())
                                {
                                    ImGui::TextDisabled("-");
                                }
                                else
                                {
                                    ImGui::TextUnformatted(player.groupId.c_str());
                                }

                                ImGui::PopID();
                            }
                        }

                        ImGui::EndTable();
                    }

                    const Player* selectedPlayer = nullptr;

                    for (const Player& player : cache)
                    {
                        if (player.instance == selectedInstance)
                        {
                            selectedPlayer = &player;
                            break;
                        }
                    }

                    ImGui::Spacing();
                    ImGui::Separator();
                    ImGui::TextUnformatted("Selected Player Inspector");

                    ImGui::BeginChild("##PlayerInspector", ImVec2(0.0f, 220.0f), true);

                    if (!selectedPlayer)
                    {
                        ImGui::TextDisabled("Select a player row to inspect its cached state.");
                    }
                    else
                    {
                        const Player& player = *selectedPlayer;

                        ImGui::TextColored(GetStateColour(player), "%s | %s | %s", player.name.empty() ? "<unnamed>" : player.name.c_str(),
                                           GetPlayerType(player), GetStateText(player));

                        ImGui::Text("Class: %s", player.className.c_str());

                        ImGui::Text("Instance: 0x%016llX", static_cast<unsigned long long>(player.instance));

                        ImGui::Separator();

                        if (ImGui::CollapsingHeader("Runtime Cache", ImGuiTreeNodeFlags_DefaultOpen))
                        {
                            ImGui::Text("Location: %.3f, %.3f, %.3f", player.location.x, player.location.y, player.location.z);

                            ImGui::Text("Distance: %dm", player.distance);

                            ImGui::Text("Rotation Raw: %.3f, %.3f", player.rotationRAW.x, player.rotationRAW.y);

                            ImGui::Text("Rotation Corrected: %.3f, %.3f", player.rotation.x, player.rotation.y);

                            ImGui::Text("Health ETag: %d", player.healthETAG);

                            ImGui::Text("Aiming: %s", player.isAiming ? "YES" : "NO");

                            ImGui::Text("Dead: %s | Exfil: %s", player.isDead ? "YES" : "NO", player.hasExfiled ? "YES" : "NO");
                        }

                        if (ImGui::CollapsingHeader("Equipment Cache"))
                        {
                            ImGui::Text("Initialised: %s", player.equipInited ? "YES" : "NO");

                            ImGui::Text("Slot Count: %zu", player._slots.size());

                            ImGui::Text("Value: %d", player.playerValue);

                            ImGui::Text("Item In Hand: %s", player.itemInHand.empty() ? "-" : player.itemInHand.c_str());

                            ImGui::Text("Hands Controller: 0x%016llX", static_cast<unsigned long long>(player.P_HandsController));

                            if (!player._slots.empty() && ImGui::TreeNode("Cached Slots"))
                            {
                                for (const auto& slot : player._slots)
                                {
                                    ImGui::BulletText("%s | %s | %d | %s", slot.name.c_str(), slot.equipName.empty() ? "-" : slot.equipName.c_str(), slot.price,
                                                      slot.wanted ? "WANTED" : "");
                                }

                                ImGui::TreePop();
                            }
                        }

                        if (ImGui::CollapsingHeader("Pointers"))
                        {
                            DrawPointerLine("Bone Matrix", player.playerBoneMatrixPtr);

                            DrawPointerLine("Observed Controller", player.P_ObservedPlayerController);

                            DrawPointerLine("Observed Health", player.P_ObservedHealthController);

                            DrawPointerLine("Movement Context", player.P_MovementContext);

                            DrawPointerLine("Rotation Address", player.P_RotationAddress);

                            DrawPointerLine("Inventory Controller Address", player.P_InventoryControllerAddr);

                            DrawPointerLine("Hands Controller Address", player.P_HandsControllerAddr);

                            DrawPointerLine("Hands Controller", player.P_HandsController);

                            DrawPointerLine("Profile", player.P_Profile);

                            DrawPointerLine("Profile Info", player.P_Info);

                            DrawPointerLine("Player Body", player.P_Body);

                            DrawPointerLine("PWA", player.P_PWA);

                            DrawPointerLine("Corpse Address", player.P_CorpseAddr);

                            DrawPointerLine("Corpse Class", player.P_CorpseClass);
                        }

                        if (ImGui::CollapsingHeader("Bones"))
                        {
                            ImGui::Text("Bone Pointers: %zu / %zu", CountValidBonePtrs(player), player.bonePtrs.size());

                            ImGui::Text("Need Pointer Resolve: %s", player.bonePointersNeedResolve ? "YES" : "NO");

                            ImGui::Text("Base/LFoot/RFoot Ready: %s", HasMinimalBones(player) ? "YES" : "NO");

                            const glm::vec3 base = BonePositionAt(player, boneListIndexes::Base);

                            const glm::vec3 lFoot = BonePositionAt(player, boneListIndexes::LFoot);

                            const glm::vec3 rFoot = BonePositionAt(player, boneListIndexes::RFoot);

                            ImGui::Text("Base:  %.2f, %.2f, %.2f", base.x, base.y, base.z);

                            ImGui::Text("LFoot: %.2f, %.2f, %.2f", lFoot.x, lFoot.y, lFoot.z);

                            ImGui::Text("RFoot: %.2f, %.2f, %.2f", rFoot.x, rFoot.y, rFoot.z);

                            if (ImGui::TreeNode("All Bone Pointers"))
                            {
                                for (size_t i = 0; i < player.bonePtrs.size(); ++i)
                                {
                                    const uint64_t ptr = player.bonePtrs[i];

                                    const bool valid = IsValidPtr(ptr);

                                    ImGui::TextColored(
                                        valid ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.30f, 0.30f, 1.0f), "[%02zu] BoneId %d | 0x%016llX", i,
                                        i < player.boneList.size() ? static_cast<int>(player.boneList[i]) : -1, static_cast<unsigned long long>(ptr));
                                }

                                ImGui::TreePop();
                            }
                        }
                    }

                    ImGui::EndChild();

                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Camera"))
                {
                    const CameraManagerSnapshot cameraSnapshot = cameraManagerTest.snapshot();
                    const CameraManagerState& cameraState = *cameraSnapshot;
                    const bool fpsReady = Utils::valid_pointer(cameraState.fpsCamera);
                    const bool opticReady = Utils::valid_pointer(cameraState.opticCamera);
                    const bool cameraHealthy = cameraState.valid && fpsReady;
                    const bool opticSampleReady = cameraState.opticRequested && cameraState.opticMatrixValid;

                    ImGui::SeparatorText("Status");
                    ImGui::TextColored(cameraHealthy ? ImVec4(0.35f, 0.90f, 0.45f, 1.0f) : ImVec4(0.95f, 0.55f, 0.25f, 1.0f), "Camera %s",
                                       cameraHealthy ? "READY" : "NEEDS ATTENTION");
                    ImGui::SameLine();
                    ImGui::Text("| Screen projection: %s | Matrix: %s", cameraState.usingOptic ? "OPTIC" : "FPS", cameraState.valid ? "READY" : "INVALID");
                    ImGui::Text("FPS path: %s | Optic path: %s | ADS: %s | Magnified: %s | Magnified optic requested: %s", fpsReady ? "READY" : "MISSING", opticReady ? "READY" : "MISSING",
                                cameraState.ads ? "YES" : "NO", cameraState.scoped ? "YES" : "NO", cameraState.opticRequested ? "YES" : "NO");
                    ImGui::Text("AllCameras cache: FPS %s | Optic %s | Using: FPS %s / Optic %s",
                                Utils::valid_pointer(cameraState.allCamerasFpsCamera) ? "CACHED" : "MISSING",
                                Utils::valid_pointer(cameraState.allCamerasOpticCamera) ? "CACHED" : "MISSING",
                                cameraState.fpsFromAllCameras ? "ALLCAMERAS" : "MANAGER",
                                cameraState.opticFromAllCameras ? "ALLCAMERAS" : "MANAGER");
                    ImGui::Text("Zoom %.2fx | Sight %d/%zu | Stacked match: %s", cameraState.magnification, cameraState.activeSightVectorIndex,
                                cameraState.sights.size(), cameraState.stackedSightResolved ? "YES" : "NO");
                    ImGui::Text("Renderer uses: %s matrix (%s)", cameraState.usingOptic ? "OPTIC" : "FPS",
                                cameraState.usingOptic ? (cameraState.opticFromAllCameras ? "AllCameras" : "OpticCameraManager") :
                                (cameraState.fpsFromAllCameras ? "AllCameras" : "CameraManager"));
                    if (cameraState.opticRequested)
                    {
                        ImGui::Text("Optic matrix sample: %s | FPS FOV %.2f | aspect %.3f | scale %.3f / %.3f",
                                    opticSampleReady ? "READY" : "UNAVAILABLE", cameraState.fpsFov, cameraState.fpsAspect,
                                    cameraState.opticScaleX, cameraState.opticScaleY);
                        if (opticSampleReady && !cameraState.usingOptic)
                            ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.20f, 1.0f), "FPS FOV/aspect unavailable; using FPS projection.");
                    }

                    if (cameraState.opticRequested && !opticReady)
                    {
                        ImGui::TextColored(ImVec4(1.0f, 0.65f, 0.20f, 1.0f), "Warning: optic camera path is unavailable.");
                    }
                    if (!cameraState.valid)
                    {
                        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Warning: the active view matrix is invalid.");
                        if (!cameraState.cameraSampleFailure.empty())
                        {
                            ImGui::TextWrapped("Camera rejected at: %s", cameraState.cameraSampleFailure.c_str());
                        }
                    }
                    if (cameraState.opticRequested && !cameraState.opticCameraFailure.empty())
                        ImGui::TextWrapped("Optic camera: %s", cameraState.opticCameraFailure.c_str());
                    if (ImGui::CollapsingHeader("Optic selection details"))
                    {
                        DebugTextBool("ADS", cameraState.ads);
                        DebugTextBool("Magnified scope", cameraState.scoped);
                        DebugTextBool("Magnified optic requested", cameraState.opticRequested);
                        DebugTextBool("Optic matrix sampled", opticSampleReady);
                        DebugTextBool("Optic screen projection", cameraState.usingOptic);
                        DebugTextBool("Stacked sight resolved", cameraState.stackedSightResolved);

                        for (const CameraSightState& sight : cameraState.sights)
                        {
                            ImGui::Text("[%d] scope %d mode %d | %.2fx | raw FOV %.2f | %s%s", sight.opticsListIndex, sight.selectedScope, sight.selectedMode,
                                        sight.resolvedZoom, sight.scopeZoomValue, sight.valid ? "VALID" : "INVALID", sight.selectedByCurrentOptic ? " | CURRENT" : "");
                        }
                    }

                    if (ImGui::CollapsingHeader("Pointer details"))
                    {
                        DebugTextPtr("FPS camera", cameraState.fpsCamera);
                        DebugTextPtr("Optic camera", cameraState.opticCamera);
                        DebugTextPtr("Active camera", cameraState.activeCamera);
                        DebugTextPtr("Active matrix address", cameraState.activeViewMatrixAddress);
                        DebugTextPtr("AllCameras global", cameraState.allCamerasGlobal);
                        DebugTextPtr("AllCameras FPS", cameraState.allCamerasFpsCamera);
                        DebugTextPtr("AllCameras optic", cameraState.allCamerasOpticCamera);
                        DebugTextPtr("EFT camera manager", cameraState.eftCameraManager);
                        DebugTextPtr("Optic camera manager", cameraState.opticCameraManager);
                        DebugTextPtr("Current optic sight", cameraState.currentOpticSight);
                        DebugTextPtr("Current scope transform", cameraState.currentOpticScopeTransform);
                        ImGui::Text("Matrix offset: 0x%X", cameraState.viewMatrixOffset);
                        ImGui::Text("AllCameras offset path: %s | busy skips: %llu", cameraState.usedAllCamerasOffset ? "YES" : "NO",
                                    static_cast<unsigned long long>(cameraState.busyReadSkips));
                    }

                    if (ImGui::CollapsingHeader("Matrix validation"))
                    {
                        DebugMatrixSummary("Renderer matrix", cameraState.viewMatrix);
                        DebugMatrixSummary("FPS camera matrix", cameraState.mainViewProjection);
                        if (cameraState.opticMatrixValid)
                            DebugMatrixSummary("Optic camera matrix", cameraState.opticViewProjection);
                        else
                            ImGui::Text("Optic camera matrix: NOT SAMPLED");
                        if (cameraState.fpsMatrixDelta >= 0.0f)
                            ImGui::Text("FPS matrix change since last sample: %.6f", cameraState.fpsMatrixDelta);
                        if (cameraState.opticMatrixDelta >= 0.0f)
                            ImGui::Text("Optic matrix change since last sample: %.6f", cameraState.opticMatrixDelta);
                        ImGui::TextDisabled("A zero change is expected while the camera is still.");
                    }

                    if (ImGui::CollapsingHeader("Camera sample telemetry"))
                    {
                        const auto now = std::chrono::steady_clock::now();
                        const double ageMs = cameraState.publishedAt == std::chrono::steady_clock::time_point{} ||
                            now < cameraState.publishedAt ? -1.0 :
                            std::chrono::duration<double, std::milli>(now - cameraState.publishedAt).count();
                        ImGui::Text("Packet %llu | age %.1f ms | DMA busy skips %llu",
                                    static_cast<unsigned long long>(cameraState.version), ageMs,
                                    static_cast<unsigned long long>(cameraState.busyReadSkips));
                        ImGui::Text("DMA recovery epoch: %llu", static_cast<unsigned long long>(mem.GetDmaRecoveryEpoch()));
                    }

                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Aim"))
                {
                    const std::optional<TargetResult> liveTarget = readOnlyAim.getLiveTarget();
                    const std::optional<TargetResult> activeTarget = readOnlyAim.getActiveTarget();
                    const AimReferencePoint aimReference = readOnlyAim.resolveAimReference();
                    const CameraManagerSnapshot aimCameraSnapshot = cameraManagerTest.snapshot();
                    const bool cameraReady = aimCameraSnapshot && aimCameraSnapshot->valid;
                    const bool deviceReady = inputDevice.IsConnected();
                    const bool referenceReady = aimReference.valid;

                    ImGui::SeparatorText("Pipeline");
                    ImGui::Text("Enabled: %s | Worker: %s | Camera: %s | Device: %s", aimGlobals::aimEnabled ? "YES" : "NO",
                                appGlobals::runThreads.load(std::memory_order_acquire) ? "RUNNING" : "IDLE", cameraReady ? "READY" : "MISSING",
                                deviceReady ? "CONNECTED" : "DISCONNECTED");
                    if (referenceReady)
                        ImGui::Text("Reference: FIREPORT at %.1f, %.1f | VALID", aimReference.pos.x, aimReference.pos.y);
                    else
                        ImGui::Text("Reference: FIREPORT | INVALID (not used)");

                    if (aimGlobals::aimEnabled && !referenceReady)
                    {
                        ImGui::TextColored(ImVec4(1.0f, 0.70f, 0.25f, 1.0f), "Fireport unavailable for this weapon; target movement is paused.");
                    }

                    if (aimGlobals::aimEnabled && (!cameraReady || !deviceReady || !referenceReady))
                    {
                        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.20f, 1.0f), "Aim is enabled, but its input pipeline is not ready.");
                    }

                    ImGui::SeparatorText("Selection");
                    ImGui::Text("Mode: %s | Lock: %s | FOV: %.0f px | Range: %d m", aimGlobals::targetMode == TargetMode::CQB ? "CQB" : "FOV",
                                aimGlobals::targetLock ? "ON" : "OFF", aimGlobals::aimFOV, aimGlobals::aimDistance);
                    ImGui::Text("Smoothing: %.2f | Bone mode: %s", aimGlobals::aimSmooth,
                                aimGlobals::aimClosestBoneToFireport ? "Closest Bone" : "Selected Bones");
                    ImGui::Text("Speed: %.0f px/s | Deadzone: %.1f px", aimGlobals::aimSpeedPixelsPerSecond, aimGlobals::aimDeadzonePixels);

                    auto drawTarget = [&](const char* label, const std::optional<TargetResult>& target)
                    {
                        ImGui::SeparatorText(label);
                        if (!target)
                        {
                            ImGui::TextDisabled("No valid target");
                            return;
                        }

                        const float errorX = target->screenPos.x - aimReference.pos.x;
                        const float errorY = target->screenPos.y - aimReference.pos.y;
                        ImGui::Text("%s | %s | %.1f m | %.1f px", target->player.name.empty() ? "<unnamed>" : target->player.name.c_str(),
                                    target->player.isAi ? "AI" : "PLAYER", std::sqrt(target->worldDistanceSq), std::sqrt(target->screenDistanceSq));
                        ImGui::Text("Bone %d | Screen %.1f, %.1f | Error %.1f, %.1f px", static_cast<int>(target->selectedBone), target->screenPos.x,
                                    target->screenPos.y, errorX, errorY);

                        ImGui::PushID(label);
                        if (ImGui::CollapsingHeader("Details"))
                        {
                            ImGui::Text("Instance: 0x%016llX", static_cast<unsigned long long>(target->player.instance));
                            ImGui::Text("World bone: %.2f, %.2f, %.2f", target->boneWorldPos.x, target->boneWorldPos.y, target->boneWorldPos.z);
                        }
                        ImGui::PopID();
                    };

                    drawTarget("Best candidate", liveTarget);
                    drawTarget("Locked / active target", activeTarget);
                    ImGui::TextDisabled("Configure aim in the MAKCU / FERRUM Aim tab; this page is runtime diagnostics.");

                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Features"))
                {
                    const PlayerSnapshot featurePlayers = registeredPlayers.getCacheSnapshot();
                    const std::vector<LootEntity> lootCache = Loot.getCacheLoot();
                    const std::size_t grenadeCount = explosiveManager.getGrenadeCount();
                    const std::size_t tripwireCount = explosiveManager.getTripwireCount();
                    const std::vector<QuestData> activeQuests = GetQuestDataActiveSnapshot();
                    const std::size_t equipmentReady = static_cast<std::size_t>(
                        std::count_if(featurePlayers->begin(), featurePlayers->end(), [](const Player& player) { return player.equipInited; }));

                    ImGui::SeparatorText("Cache overview");
                    if (ImGui::BeginTable("FeatureCacheOverview", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
                    {
                        ImGui::TableSetupColumn("Feature");
                        ImGui::TableSetupColumn("Requested");
                        ImGui::TableSetupColumn("Cached");
                        ImGui::TableSetupColumn("Interval");
                        ImGui::TableSetupColumn("Lane");
                        ImGui::TableHeadersRow();

                        auto drawFeatureRow = [](const char* name, const char* requested, std::size_t cached, double intervalMs, const char* lane)
                        {
                            ImGui::TableNextRow();
                            ImGui::TableSetColumnIndex(0);
                            ImGui::TextUnformatted(name);
                            ImGui::TableSetColumnIndex(1);
                            ImGui::TextUnformatted(requested);
                            ImGui::TableSetColumnIndex(2);
                            ImGui::Text("%zu", cached);
                            ImGui::TableSetColumnIndex(3);
                            ImGui::Text("%.0f ms", intervalMs);
                            ImGui::TableSetColumnIndex(4);
                            ImGui::TextUnformatted(lane);
                        };

                        drawFeatureRow("Equipment", radarGlobals::getPlayerEquip ? "RADAR" : "OFF", equipmentReady, globals::taskPlayersEquipment,
                                       "BACKGROUND");
                        drawFeatureRow("Loot",
                                       radarGlobals::drawLoot && espGlobals::drawLoot ? "RADAR + ESP"
                                       : radarGlobals::drawLoot                       ? "RADAR"
                                       : espGlobals::drawLoot                         ? "ESP"
                                                                                      : "OFF",
                                       lootCache.size(), globals::taskLoot, "BACKGROUND");
                        drawFeatureRow("Grenades",
                                       radarGlobals::drawGrenades && espGlobals::drawGrenades ? "RADAR + ESP"
                                       : radarGlobals::drawGrenades                           ? "RADAR"
                                       : espGlobals::drawGrenades                             ? "ESP"
                                                                                              : "OFF",
                                       grenadeCount, globals::taskGrenades, "HIGH");
                        drawFeatureRow("Tripwires",
                                       radarGlobals::drawTripwires && espGlobals::drawTripwires ? "RADAR + ESP"
                                       : radarGlobals::drawTripwires                             ? "RADAR"
                                       : espGlobals::drawTripwires                               ? "ESP"
                                                                                                 : "OFF",
                                       tripwireCount, globals::taskTripWire, "BACKGROUND");
                        drawFeatureRow("Quests",
                                       radarGlobals::drawQuestHelper && espGlobals::drawQuestHelper ? "RADAR + ESP"
                                       : radarGlobals::drawQuestHelper                              ? "RADAR"
                                       : espGlobals::drawQuestHelper                                ? "ESP"
                                                                                                    : "OFF",
                                       activeQuests.size(), globals::taskQuest, "BACKGROUND");
                        drawFeatureRow("Exfils",
                                       radarGlobals::drawExfils && espGlobals::drawExfil ? "RADAR + ESP"
                                       : radarGlobals::drawExfils                        ? "RADAR"
                                       : espGlobals::drawExfil                           ? "ESP"
                                                                                         : "OFF",
                                       0, globals::taskExfil, "NORMAL");
                        ImGui::EndTable();
                    }

                    ImGui::TextDisabled("Exfil count is omitted until its legacy cache exposes a safe snapshot.");

                    if (ImGui::CollapsingHeader("Feature switches"))
                    {
                        ImGui::Text("Radar: players %s | loot %s | grenades %s | tripwires %s | quests %s | exfils %s", "ON",
                                    radarGlobals::drawLoot ? "ON" : "OFF", radarGlobals::drawGrenades ? "ON" : "OFF",
                                    radarGlobals::drawTripwires ? "ON" : "OFF", radarGlobals::drawQuestHelper ? "ON" : "OFF",
                                    radarGlobals::drawExfils ? "ON" : "OFF");
                        ImGui::Text("ESP: %s | players %s | loot %s | grenades %s | tripwires %s | quests %s | exfils %s",
                                    espGlobals::espEnabled ? "ON" : "OFF", "ON", espGlobals::drawLoot ? "ON" : "OFF",
                                    espGlobals::drawGrenades ? "ON" : "OFF", espGlobals::drawTripwires ? "ON" : "OFF",
                                    espGlobals::drawQuestHelper ? "ON" : "OFF", espGlobals::drawExfil ? "ON" : "OFF");
                    }

                    if (ImGui::CollapsingHeader("Grenade source details"))
                    {
                        DebugTextPtr("Local game world", explosiveManager.getLocalGameWorld());
                        DebugTextPtr("Controller", explosiveManager.getGrenadesController());
                        DebugTextPtr("Unity list", explosiveManager.getGrenadesListPointer());
                        ImGui::Text("Last list count: %zu | Read: %s", explosiveManager.getLastUnityListCount(),
                                    explosiveManager.lastUnityListReadSucceeded() ? "OK" : "FAILED / NOT RUN");
                    }

                    if (ImGui::CollapsingHeader("Tripwire source details"))
                    {
                        DebugTextPtr("Logic processor", explosiveManager.getSynchronizableObjectLogicProcessor());
                        DebugTextPtr("Active list", explosiveManager.getActiveSynchronizableObjectsListPointer());
                        DebugTextPtr("Static list", explosiveManager.getStaticSynchronizableObjectsListPointer());
                        ImGui::Text("Source counts: active %zu | static %zu | cached tripwires %zu",
                                    explosiveManager.getLastActiveSynchronizableObjectCount(),
                                    explosiveManager.getLastStaticSynchronizableObjectCount(), tripwireCount);
                    }

                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Loot"))
                {
                    const std::vector<LootEntity> cacheLoot = Loot.getCacheLoot();

                    size_t pendingCount = 0;
                    size_t failedCount = 0;
                    size_t successfulCount = 0;

                    size_t validPositionCount = 0;
                    size_t invalidPositionCount = 0;

                    size_t itemCount = 0;
                    size_t questItemCount = 0;
                    size_t containerCount = 0;
                    size_t corpseCount = 0;
                    size_t airdropCount = 0;
                    size_t wantedCount = 0;

                    for (const auto& item : cacheLoot)
                    {
                        if (item.pendingResolve)
                        {
                            ++pendingCount;
                            continue;
                        }

                        if (item.failed)
                        {
                            ++failedCount;
                            continue;
                        }

                        ++successfulCount;

                        if (item.hasValidPosition)
                            ++validPositionCount;
                        else
                            ++invalidPositionCount;

                        if (item.isItem())
                            ++itemCount;

                        if (item.isQuestItem())
                            ++questItemCount;

                        if (item.isContainer())
                            ++containerCount;

                        if (item.isCorpse())
                            ++corpseCount;

                        if (item.isAirdrop())
                            ++airdropCount;

                        if (item.wanted)
                            ++wantedCount;
                    }

                    const bool lootListPValid = Utils::valid_pointer(Loot.lootListP);

                    const bool lootListPtrValid = Utils::valid_pointer(Loot.lootListPtr);

                    const ImVec4 goodColour{0.25f, 0.90f, 0.25f, 1.00f};

                    const ImVec4 badColour{0.95f, 0.25f, 0.25f, 1.00f};

                    const ImVec4 warningColour{0.95f, 0.75f, 0.20f, 1.00f};

                    // pointers

                    ImGui::SeparatorText("Main Pointers");

                    if (ImGui::BeginTable("##loot_main_pointers", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp))
                    {
                        ImGui::TableSetupColumn("Pointer");
                        ImGui::TableSetupColumn("Address");
                        ImGui::TableSetupColumn("State");
                        ImGui::TableHeadersRow();

                        ImGui::TableNextRow();

                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted("lootListP");

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("0x%llX", static_cast<unsigned long long>(Loot.lootListP));

                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextColored(lootListPValid ? goodColour : badColour, lootListPValid ? "Valid" : "Invalid");

                        ImGui::TableNextRow();

                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted("lootListPtr");

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("0x%llX", static_cast<unsigned long long>(Loot.lootListPtr));

                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextColored(lootListPtrValid ? goodColour : badColour, lootListPtrValid ? "Valid" : "Invalid");

                        ImGui::EndTable();
                    }

                    // cache summary

                    ImGui::Spacing();
                    ImGui::SeparatorText("Cache Summary");

                    if (ImGui::BeginTable("##loot_cache_summary", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame))
                    {
                        ImGui::TableSetupColumn("Live Count");
                        ImGui::TableSetupColumn("Cached");
                        ImGui::TableSetupColumn("Pending");
                        ImGui::TableSetupColumn("Successful");
                        ImGui::TableSetupColumn("Failed");
                        ImGui::TableHeadersRow();

                        ImGui::TableNextRow();

                        ImGui::TableSetColumnIndex(0);
                        ImGui::Text("%ld", Loot.lootCount);

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%zu", cacheLoot.size());

                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextColored(pendingCount == 0 ? goodColour : warningColour, "%zu", pendingCount);

                        ImGui::TableSetColumnIndex(3);
                        ImGui::TextColored(goodColour, "%zu", successfulCount);

                        ImGui::TableSetColumnIndex(4);
                        ImGui::TextColored(failedCount == 0 ? goodColour : badColour, "%zu", failedCount);

                        ImGui::EndTable();
                    }

                    if (Loot.lootCount > 0)
                    {
                        const float cacheRatio = std::clamp(static_cast<float>(cacheLoot.size()) / static_cast<float>(Loot.lootCount), 0.0f, 1.0f);

                        char overlay[64]{};

                        std::snprintf(overlay, sizeof(overlay), "%zu / %ld cached", cacheLoot.size(), Loot.lootCount);

                        ImGui::ProgressBar(cacheRatio, ImVec2(-FLT_MIN, 0.0f), overlay);
                    }

                    // resolved summary

                    ImGui::Spacing();
                    ImGui::SeparatorText("Resolved Types");

                    if (ImGui::BeginTable("##loot_type_summary", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame))
                    {
                        ImGui::TableSetupColumn("Type");
                        ImGui::TableSetupColumn("Count");
                        ImGui::TableSetupColumn("Type");
                        ImGui::TableSetupColumn("Count");

                        ImGui::TableNextRow();

                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted("Loose Items");

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%zu", itemCount);

                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextUnformatted("Quest Items");

                        ImGui::TableSetColumnIndex(3);
                        ImGui::Text("%zu", questItemCount);

                        ImGui::TableNextRow();

                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted("Containers");

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%zu", containerCount);

                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextUnformatted("Corpses");

                        ImGui::TableSetColumnIndex(3);
                        ImGui::Text("%zu", corpseCount);

                        ImGui::TableNextRow();

                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted("Airdrops");

                        ImGui::TableSetColumnIndex(1);
                        ImGui::Text("%zu", airdropCount);

                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextUnformatted("Wanted");

                        ImGui::TableSetColumnIndex(3);
                        ImGui::Text("%zu", wantedCount);

                        ImGui::TableNextRow();

                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted("Valid Positions");

                        ImGui::TableSetColumnIndex(1);
                        ImGui::TextColored(goodColour, "%zu", validPositionCount);

                        ImGui::TableSetColumnIndex(2);
                        ImGui::TextUnformatted("Invalid Positions");

                        ImGui::TableSetColumnIndex(3);
                        ImGui::TextColored(invalidPositionCount == 0 ? goodColour : warningColour, "%zu", invalidPositionCount);

                        ImGui::EndTable();
                    }

                    ImGui::Spacing();

                    // Pending entries

                    if (ImGui::CollapsingHeader("Pending Cache Entries", pendingCount > 0 ? ImGuiTreeNodeFlags_DefaultOpen : 0))
                    {
                        if (pendingCount == 0)
                        {
                            ImGui::TextColored(goodColour, "No pending loot entries.");
                        }
                        else if (ImGui::BeginTable("##pending_loot_entries", 6,
                                                   ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                                                       ImGuiTableFlags_SizingStretchProp,
                                                   ImVec2(0.0f, 260.0f)))
                        {
                            ImGui::TableSetupScrollFreeze(0, 1);

                            ImGui::TableSetupColumn("Instance", ImGuiTableColumnFlags_WidthFixed, 125.0f);

                            ImGui::TableSetupColumn("Class");
                            ImGui::TableSetupColumn("Object Name");

                            ImGui::TableSetupColumn("Attempt", ImGuiTableColumnFlags_WidthFixed, 75.0f);

                            ImGui::TableSetupColumn("Position", ImGuiTableColumnFlags_WidthFixed, 80.0f);

                            ImGui::TableSetupColumn("Last Failure", ImGuiTableColumnFlags_WidthStretch, 2.0f);

                            ImGui::TableHeadersRow();

                            for (const auto& item : cacheLoot)
                            {
                                if (!item.pendingResolve)
                                    continue;

                                ImGui::PushID(reinterpret_cast<const void*>(static_cast<uintptr_t>(item.instance)));

                                ImGui::TableNextRow();

                                ImGui::TableSetColumnIndex(0);
                                ImGui::Text("0x%llX", static_cast<unsigned long long>(item.instance));

                                ImGui::TableSetColumnIndex(1);
                                ImGui::TextUnformatted(item.m_objectClassName.empty() ? "<unknown>" : item.m_objectClassName.c_str());

                                ImGui::TableSetColumnIndex(2);
                                ImGui::TextUnformatted(item.gameObjectName.empty() ? "<unknown>" : item.gameObjectName.c_str());

                                ImGui::TableSetColumnIndex(3);
                                ImGui::Text("%u / 20", static_cast<unsigned>(item.resolveAttempts));

                                ImGui::TableSetColumnIndex(4);
                                ImGui::TextColored(item.hasValidPosition ? goodColour : warningColour, item.hasValidPosition ? "Valid" : "Invalid");

                                ImGui::TableSetColumnIndex(5);
                                ImGui::TextWrapped(item.failureReason.empty() ? "<no reason>" : item.failureReason.c_str());

                                ImGui::PopID();
                            }

                            ImGui::EndTable();
                        }
                    }

                    // failed entries

                    if (ImGui::CollapsingHeader("Failed Cache Entries", failedCount > 0 ? ImGuiTreeNodeFlags_DefaultOpen : 0))
                    {
                        if (failedCount == 0)
                        {
                            ImGui::TextColored(goodColour, "No failed loot entries.");
                        }
                        else if (ImGui::BeginTable("##failed_loot_entries", 6,
                                                   ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
                                                       ImGuiTableFlags_SizingStretchProp,
                                                   ImVec2(0.0f, 260.0f)))
                        {
                            ImGui::TableSetupScrollFreeze(0, 1);

                            ImGui::TableSetupColumn("Instance", ImGuiTableColumnFlags_WidthFixed, 125.0f);

                            ImGui::TableSetupColumn("Class");
                            ImGui::TableSetupColumn("Object Name");

                            ImGui::TableSetupColumn("Attempts", ImGuiTableColumnFlags_WidthFixed, 75.0f);

                            ImGui::TableSetupColumn("Position", ImGuiTableColumnFlags_WidthFixed, 80.0f);

                            ImGui::TableSetupColumn("Failure Reason", ImGuiTableColumnFlags_WidthStretch, 2.0f);

                            ImGui::TableHeadersRow();

                            for (const auto& item : cacheLoot)
                            {
                                if (!item.failed)
                                    continue;

                                ImGui::PushID(reinterpret_cast<const void*>(static_cast<uintptr_t>(item.instance)));

                                ImGui::TableNextRow();

                                ImGui::TableSetColumnIndex(0);
                                ImGui::Text("0x%llX", static_cast<unsigned long long>(item.instance));

                                ImGui::TableSetColumnIndex(1);
                                ImGui::TextUnformatted(item.m_objectClassName.empty() ? "<unknown>" : item.m_objectClassName.c_str());

                                ImGui::TableSetColumnIndex(2);
                                ImGui::TextUnformatted(item.gameObjectName.empty() ? "<unknown>" : item.gameObjectName.c_str());

                                ImGui::TableSetColumnIndex(3);
                                ImGui::Text("%u", static_cast<unsigned>(item.resolveAttempts));

                                ImGui::TableSetColumnIndex(4);
                                ImGui::TextColored(item.hasValidPosition ? goodColour : badColour, item.hasValidPosition ? "Valid" : "Invalid");

                                ImGui::TableSetColumnIndex(5);
                                ImGui::TextWrapped(item.failureReason.empty() ? "<no reason>" : item.failureReason.c_str());

                                ImGui::PopID();
                            }

                            ImGui::EndTable();
                        }
                    }

                    // airdrop

                    if (ImGui::CollapsingHeader("Airdrop Entries"))
                    {
                        if (airdropCount == 0)
                        {
                            ImGui::TextUnformatted("No successfully resolved airdrops currently cached.");
                        }
                        else if (ImGui::BeginTable("##airdrop_entries", 6,
                                                   ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                                       ImGuiTableFlags_SizingStretchProp))
                        {
                            ImGui::TableSetupColumn("Instance");
                            ImGui::TableSetupColumn("Position State");
                            ImGui::TableSetupColumn("Distance");
                            ImGui::TableSetupColumn("X");
                            ImGui::TableSetupColumn("Y");
                            ImGui::TableSetupColumn("Z");
                            ImGui::TableHeadersRow();

                            for (const auto& item : cacheLoot)
                            {
                                if (item.pendingResolve || item.failed)
                                    continue;

                                if (!item.isAirdrop())
                                    continue;

                                ImGui::TableNextRow();

                                ImGui::TableSetColumnIndex(0);
                                ImGui::Text("0x%llX", static_cast<unsigned long long>(item.instance));

                                ImGui::TableSetColumnIndex(1);
                                ImGui::TextColored(item.hasValidPosition ? goodColour : warningColour, item.hasValidPosition ? "Valid" : "Awaiting Update");

                                ImGui::TableSetColumnIndex(2);
                                ImGui::Text("%d", item.distance);

                                ImGui::TableSetColumnIndex(3);
                                ImGui::Text("%.2f", item.worldLocation.x);

                                ImGui::TableSetColumnIndex(4);
                                ImGui::Text("%.2f", item.worldLocation.y);

                                ImGui::TableSetColumnIndex(5);
                                ImGui::Text("%.2f", item.worldLocation.z);
                            }

                            ImGui::EndTable();
                        }
                    }

                    ImGui::EndTabItem();
                }

                ImGui::EndTabBar();
            }
        }
        if (activePage == DebugPage::Map)
        {
            if (!mainGame.selectedLocation.empty())
            {
                ImGui::TextUnformatted("The below information is for debug / map position corrections, they don't stick!");
                ImGui::Separator();

                ImGui::TextUnformatted("Local Player World Position");

                const PlayerLocalStateSnapshot localState = registeredPlayers.getLocalStateSnapshot();
                ImGui::Text("x: %.2f  y: %.2f  z: %.2f", localState->location.x, localState->location.y, localState->location.z);

                ImGui::Separator();

                ImGui::Text("Selected map: %s", mainGame.selectedLocation.c_str());

                ImGui::Spacing();

                ImGui::TextUnformatted("Map Position Correction");
                ImGui::SameLine();

                ImGui::TextDisabled("(?)");
                if (ImGui::IsItemHovered())
                {
                    ImGui::BeginTooltip();
                    ImGui::TextUnformatted("Step controls:");
                    ImGui::BulletText("Click +/- to change by 0.1");
                    ImGui::BulletText("Hold Ctrl and click +/- to change by 1.0");
                    ImGui::EndTooltip();
                }

                ImGui::PushItemWidth(120.0f);

                ImGui::InputFloat("Config X", &currentMap::configX, 0.1f, 1.0f, "%.2f");

                ImGui::InputFloat("Config Y", &currentMap::configY, 0.1f, 1.0f, "%.2f");

                ImGui::InputFloat("Config Scale", &currentMap::configScale, 0.1f, 1.0f, "%.2f");

                // prevent scale going to 0 or negative
                if (currentMap::configScale < 0.1f)
                    currentMap::configScale = 0.1f;

                ImGui::PopItemWidth();

                ImGui::Separator();

                ImGui::Text("Current config: X %.2f | Y %.2f | Scale %.2f", currentMap::configX, currentMap::configY, currentMap::configScale);

                ImGui::Text("Current Loaded Map : %s (X %.2f | Y %.2f)", currentMap::mapPathName.c_str(), currentMap::mapSizeX, currentMap::mapSizeY);
            }
            else
            {
                ImGui::TextUnformatted("NOTE : Only visible when in raid");
            }
        }
        if (activePage == DebugPage::Support)
        {
            static bool includeRecentLogs = true;
            static bool includePlayerIdentity = false;
            static SupportReportResult lastReport;
            static SupportHealthSnapshot supportHealth;
            static auto lastSupportRefresh = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();

            if (lastSupportRefresh == std::chrono::steady_clock::time_point{} || now - lastSupportRefresh >= std::chrono::milliseconds(500))
            {
                supportHealth = CaptureSupportHealthSnapshot();
                lastSupportRefresh = now;
            }

            ImGui::SeparatorText("Support snapshot");
            ImGui::TextWrapped("Export captures the current connection, DMA counters, module pointers, world and local-player state, every cached player pointer, "
                               "camera matrices, aim state, feature counts, input-device diagnostics, performance history and optional recent logs.");
            ImGui::TextDisabled("Two files are created: readable text for people and structured JSON for automated analysis. API keys are never exported.");
            ImGui::Spacing();

            const ImVec4 summaryColour = supportHealth.errorCount > 0   ? ImVec4(1.0f, 0.30f, 0.30f, 1.0f)
                                          : supportHealth.warningCount > 0 ? ImVec4(1.0f, 0.72f, 0.20f, 1.0f)
                                                                          : ImVec4(0.35f, 0.90f, 0.45f, 1.0f);
            ImGui::TextColored(summaryColour, "Current health: %zu error(s), %zu warning(s)", supportHealth.errorCount, supportHealth.warningCount);

            if (ImGui::BeginTable("##supportHealth", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp))
            {
                ImGui::TableSetupColumn("Module", ImGuiTableColumnFlags_WidthFixed, 150.0f);
                ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 130.0f);
                ImGui::TableSetupColumn("Details", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();

                for (const SupportHealthItem& item : supportHealth.items)
                {
                    ImVec4 colour(0.60f, 0.62f, 0.68f, 1.0f);
                    if (item.level == SupportHealthLevel::Good)
                        colour = ImVec4(0.35f, 0.90f, 0.45f, 1.0f);
                    else if (item.level == SupportHealthLevel::Warning)
                        colour = ImVec4(1.0f, 0.72f, 0.20f, 1.0f);
                    else if (item.level == SupportHealthLevel::Error)
                        colour = ImVec4(1.0f, 0.30f, 0.30f, 1.0f);

                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(item.module.c_str());
                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextColored(colour, "%s", item.status.c_str());
                    ImGui::TableSetColumnIndex(2);
                    ImGui::TextUnformatted(item.detail.c_str());
                }

                ImGui::EndTable();
            }

            ImGui::Spacing();
            ImGui::SeparatorText("Export options");
            ImGui::Checkbox("Include the retained console log", &includeRecentLogs);
            ImGui::Checkbox("Include player names, profile IDs and account IDs", &includePlayerIdentity);
            if (includePlayerIdentity)
            {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.20f, 1.0f), "Share carefully");
            }

            if (ImGui::Button("Export support report", ImVec2(190.0f, 32.0f)))
                lastReport = ExportSupportReport({ includeRecentLogs, includePlayerIdentity });

            ImGui::SameLine();
            if (ImGui::Button("Copy last summary", ImVec2(160.0f, 32.0f)) && !lastReport.summary.empty())
                ImGui::SetClipboardText(lastReport.summary.c_str());

            ImGui::SameLine();
            if (ImGui::Button("Copy report folder", ImVec2(165.0f, 32.0f)))
                ImGui::SetClipboardText(GetSupportReportDirectory().string().c_str());

            ImGui::TextDisabled("Report folder: %s", GetSupportReportDirectory().string().c_str());

            if (lastReport.success)
            {
                ImGui::Spacing();
                ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.45f, 1.0f), "Export complete");
                ImGui::TextWrapped("Text: %s", lastReport.textPath.string().c_str());
                ImGui::TextWrapped("JSON: %s", lastReport.jsonPath.string().c_str());
            }
            else if (!lastReport.error.empty())
            {
                ImGui::Spacing();
                ImGui::TextColored(ImVec4(1.0f, 0.30f, 0.30f, 1.0f), "Export failed: %s", lastReport.error.c_str());
            }

            ImGui::Spacing();
            ImGui::SeparatorText("How to use the report");
            ImGui::BulletText("Reproduce the problem and export while it is visible.");
            ImGui::BulletText("Prefer the JSON file when correlating pointers, failures and timings.");
            ImGui::BulletText("Use the text file for Discord or quick human inspection.");
            ImGui::BulletText("Export before reconnecting or leaving the raid so the failing state is preserved.");
        }
        menuLayout::PopContentInset();
        ImGui::EndChild();
    }
    ImGui::End();
}

static void renderLeftIcons()
{
    if (!appGlobals::runRadar.load(std::memory_order_acquire) || !appGlobals::runThreads.load(std::memory_order_acquire))
        return;

    constexpr float buttonSize = menuLayout::WidgetToolbarButtonSize;
    constexpr float buttonSpacing = menuLayout::WidgetToolbarGap;
    constexpr float leftMargin = menuLayout::WidgetToolbarX;
    constexpr float topMargin = menuLayout::WidgetToolbarY;

    const auto leftButton = [&](const char* icon, int index)
    {
        ImGui::SetCursorPos(ImVec2(leftMargin + (index * (buttonSize + buttonSpacing)), topMargin));
        return ImGui::ButtonMenu(icon, ImVec2(buttonSize, buttonSize), ImVec2(0.0f, 2.5f));
    };

    const auto showTooltip = [](const char* tooltip)
    {
        if (!ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
            return;

        ImGui::BeginTooltip();
        ImGui::TextUnformatted(tooltip);
        ImGui::EndTooltip();
    };

    const auto toggleWidget = [](bool& widget)
    {
        const bool shouldOpen = !widget;
        appMenu::widgetLoot = false;
        appMenu::widgetExfil = false;
        appMenu::widgetTopLoot = false;
        appMenu::widgetPlayers = false;
        widget = shouldOpen;
    };

    if (leftButton(ICON_FK_STREET_VIEW, 0))
    {
        mapGlobals::toggleFollowLocal();
        mapGlobals::clearFocusPoint();
    }
    showTooltip("Follow local");

    if (leftButton(ICON_FA_BOX_OPEN, 1))
        toggleWidget(appMenu::widgetLoot);
    showTooltip("Loot");

    if (leftButton(ICON_FK_SIGN_OUT, 2))
        toggleWidget(appMenu::widgetExfil);
    showTooltip("Raid extracts");

    if (leftButton(ICON_FK_CUBES, 3))
        toggleWidget(appMenu::widgetTopLoot);
    showTooltip("Top loot");

    if (leftButton(ICON_FK_USERS, 4))
        toggleWidget(appMenu::widgetPlayers);
    showTooltip("Active players");

    bool hasBlackDivision = false;
    bool hasCultist = false;
    bool hasBoss = false;
    const PlayerSnapshot playerSnapshot = registeredPlayers.getCacheSnapshot();

    for (const Player& player : *playerSnapshot)
    {
        if (!Utils::valid_pointer(player.instance) || player.isDead || player.hasExfiled)
        {
            continue;
        }

        if (player.isBlackDivision)
        {
            hasBlackDivision = true;
            continue;
        }

        if (player.isCultist)
        {
            hasCultist = true;
            continue;
        }

        if (player.isBoss)
            hasBoss = true;
    }

    constexpr float noticeFontSize = 12.0f;
    constexpr float noticeHeight = 16.0f;
    constexpr float noticeSpacing = 2.0f;
    float noticeX = leftMargin + (5.0f * (buttonSize + buttonSpacing));
    float noticeY = 2.0f;
    const auto renderRaidNotice = [&](const char* label, const glm::vec4& colour)
    {
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        ImFont* font = ImGui::GetFont();
        const ImVec2 textSize = font->CalcTextSizeA(noticeFontSize, std::numeric_limits<float>::max(), 0.0f, label);
        const ImVec2 windowPosition = ImGui::GetWindowPos();
        const ImVec2 position(windowPosition.x + noticeX, windowPosition.y + noticeY);
        const ImVec2 size(textSize.x + 12.0f, noticeHeight);
        const ImVec2 bottomRight(position.x + size.x, position.y + size.y);
        const ImVec2 textPosition(position.x + 6.0f, position.y + ((noticeHeight - textSize.y) * 0.5f));
        const ImU32 textColour = IM_COL32(static_cast<int>(colour.r * 255.0f), static_cast<int>(colour.g * 255.0f), static_cast<int>(colour.b * 255.0f),
                                          static_cast<int>(colour.a * 255.0f));

        drawList->AddRectFilled(position, bottomRight, IM_COL32(35, 37, 40, 245), 2.0f);
        drawList->AddRect(position, bottomRight, textColour, 2.0f);
        drawList->AddText(font, noticeFontSize, textPosition, textColour, label);

        if (ImGui::IsMouseHoveringRect(position, bottomRight, true))
            ImGui::SetTooltip("Detected in this raid");

        noticeY += noticeHeight + noticeSpacing;
    };

    if (hasBlackDivision)
        renderRaidNotice("Black Division", coloursGlobals::playerBlackDiv);

    if (hasCultist)
        renderRaidNotice("Cultist", coloursGlobals::playerBoss);

    if (hasBoss)
        renderRaidNotice("Boss", coloursGlobals::playerBoss);
}

static void renderMenuIcons()
{
    // Icons Menu

    std::string settingIcon = ICON_FK_COGS;
    std::string fuserIcon = ICON_FK_TELEVISION;
    std::string filterIcon = ICON_FK_FILTER;
    std::string inputDeviceIcon = ICON_FK_CROSSHAIRS;
    std::string questsIcon = ICON_FK_FILES_O;
    std::string watchlistIcon = ICON_FK_USER;
    std::string widgetDebugIcon = ICON_FK_STETHOSCOPE;
    std::string shutdownIcon = ICON_FK_TIMES;

    // view port
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    constexpr float sidebarButtonSize = 42.0f;
    constexpr float sidebarRightMargin = 10.0f;
    constexpr float sidebarTop = 10.0f;
    constexpr float sidebarStep = 48.0f;
    const float sidebarX = viewport->Size.x - sidebarButtonSize - sidebarRightMargin;
    const ImVec4 sidebarIconColour(0.94f, 0.22f, 0.25f, 1.0f);

    const auto sidebarButton = [&](const char* icon, float y)
    {
        ImGui::SetCursorPos(ImVec2(sidebarX, y));
        ImGui::PushStyleColor(ImGuiCol_Text, sidebarIconColour);
        const bool pressed = ImGui::ButtonMenu(icon, ImVec2(sidebarButtonSize, sidebarButtonSize), ImVec2(0.0f, 0.0f));
        ImGui::PopStyleColor();
        return pressed;
    };

    const auto topMenuButton = [&](const char* icon, float x)
    {
        ImGui::SetCursorPos(ImVec2(x, sidebarTop));
        ImGui::PushStyleColor(ImGuiCol_Text, sidebarIconColour);
        const bool pressed = ImGui::ButtonMenu(icon, ImVec2(sidebarButtonSize, sidebarButtonSize), ImVec2(0.0f, 0.0f));
        ImGui::PopStyleColor();
        return pressed;
    };

    // Settings Icon
    if (sidebarButton(settingIcon.c_str(), sidebarTop))
    {
        appMenu::appSettings = !appMenu::appSettings;
        closeSettingWindows("settings");
    }
    else
    {
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
        {
            ImGui::BeginTooltip();
            ImGui::Text("Settings");
            ImGui::EndTooltip();
        }
    }

    if (sidebarButton(fuserIcon.c_str(), sidebarTop + sidebarStep))
    {
        appMenu::appFuser = !appMenu::appFuser;
        closeSettingWindows("fuser");
    }
    else
    {
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
        {
            ImGui::BeginTooltip();
            ImGui::Text("ESP");
            ImGui::EndTooltip();
        }
    }

    if (sidebarButton(inputDeviceIcon.c_str(), sidebarTop + (sidebarStep * 2.0f)))
    {
        appMenu::appInputDevice = !appMenu::appInputDevice;
        closeSettingWindows("inputdevice");
    }
    else
    {
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
        {
            ImGui::BeginTooltip();
            ImGui::Text("MAKCU / FERRUM Settings");
            ImGui::EndTooltip();
        }
    }

    if (sidebarButton(filterIcon.c_str(), sidebarTop + (sidebarStep * 3.0f)))
    {
        appMenu::appLootFilters = !appMenu::appLootFilters;
        closeSettingWindows("lootfilters");
    }
    else
    {
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
        {
            ImGui::BeginTooltip();
            ImGui::Text("Loot Filters");
            ImGui::EndTooltip();
        }
    }

    if (sidebarButton(questsIcon.c_str(), sidebarTop + (sidebarStep * 4.0f)))
    {
        appMenu::appQuests = !appMenu::appQuests;
        closeSettingWindows("quests");
    }
    else
    {
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
        {
            ImGui::BeginTooltip();
            ImGui::Text("Quests");
            ImGui::EndTooltip();
        }
    }

    if (sidebarButton(watchlistIcon.c_str(), sidebarTop + (sidebarStep * 5.0f)))
    {
        appMenu::appWatchList = !appMenu::appWatchList;
        closeSettingWindows("watchlist");
    }
    else
    {
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
        {
            ImGui::BeginTooltip();
            ImGui::Text("WatchList");
            ImGui::EndTooltip();
        }
    }

    if (topMenuButton(widgetDebugIcon.c_str(), sidebarX - sidebarStep))
    {
        appMenu::widgetDebug = !appMenu::widgetDebug;
    }
    else if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
    {
        ImGui::BeginTooltip();
        ImGui::TextUnformatted("Debug");
        ImGui::EndTooltip();
    }

    if (topMenuButton(shutdownIcon.c_str(), sidebarX - (sidebarStep * 2.0f)))
    {
        appGlobals::runThreads.store(false, std::memory_order_release);
        appGlobals::runRadar.store(false, std::memory_order_release);

        void* platformWindow = viewport->PlatformHandleRaw != nullptr ? viewport->PlatformHandleRaw : viewport->PlatformHandle;
        if (HWND window = static_cast<HWND>(platformWindow); window != nullptr)
            ::PostMessageW(window, WM_CLOSE, 0, 0);
    }
    else if (ImGui::IsItemHovered(ImGuiHoveredFlags_Stationary))
    {
        ImGui::BeginTooltip();
        ImGui::TextUnformatted("Close connection and exit");
        ImGui::EndTooltip();
    }

    if (appMenu::appSettings)
        renderMenuSettings(); // display settings menu screen
    if (appMenu::appLootFilters)
        uiWidgets::renderLootFiltersMenu(); // display loot filters screen

    if (appGlobals::runRadar.load(std::memory_order_acquire) && appGlobals::runThreads.load(std::memory_order_acquire) && appMenu::widgetLoot)
        uiWidgets::renderRaidLootWidget();

    if (appMenu::widgetDebug)
        renderDebugWindow();

    if (appMenu::appFuser)
        uiWidgets::renderFuserWindow();

    if (appMenu::appQuests)
        uiWidgets::renderQuestsWindow();

    if (appMenu::appWatchList)
        watchListManager.RenderWindow();

    if (appMenu::appInputDevice)
    {
        RenderInputDeviceWindow(&appMenu::appInputDevice, globals::appWindowAlpha, []() { configManager.SaveConfig(); });
    }
}

// This is where we render certain screens depending on conditions and selections/inputs
static void renderMainScreen()
{

    // Viewport Info
    static ImGuiWindowFlags flags = ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize |
                                    ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse |
                                    ImGuiWindowFlags_NoDecoration;

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->Pos.x, viewport->Pos.y));
    ImGui::SetNextWindowSize(ImVec2(viewport->Size.x, viewport->Size.y));

    if (ImGui::Begin("MainScreen", NULL, flags))
    {
        const char* Text = "";

        const bool dmaConnected = memoryGlobals::dmaConnected.load(std::memory_order_acquire);

        const bool processFound = memoryGlobals::processFound.load(std::memory_order_acquire);

        const bool working = mem.IsInitRunning();
        const bool stopping = mem.IsDisconnectRequested();

        if (stopping)
        {
            Text = "Disconnecting DMA";
        }
        else if (working && !dmaConnected)
        {
            Text = "Connecting to DMA";
        }
        else if (!dmaConnected)
        {
            Text = "Waiting for DMA Connection";
        }
        else if (!processFound)
        {
            Text = "Waiting for Process";
        }
        else if (!appGlobals::runRadar.load(std::memory_order_acquire))
        {
            Text = "Waiting for Raid Start";
        }
        else
        {
            Text = "Connected";
        }

        const bool waitingForRaid = !appGlobals::runRadar.load(std::memory_order_acquire);
        RenderWaitingSnow(waitingForRaid);

        // display text if not in raid or runRadar is not set true
        if (waitingForRaid)
        {
            ImVec2 centerScreen = viewport->GetWorkCenter();

            ImFont* radarFont = GetSelectedRadarFont();
            if (radarFont != nullptr)
                ImGui::PushFont(radarFont);

            DrawRadarMainText(centerScreen.x, centerScreen.y, {1, 0, 0, 1}, Text);

            const bool showDmaConnectionHint = !dmaConnected && !working && !stopping;
            const float statusTextY = showDmaConnectionHint ? centerScreen.y + 72.0f : centerScreen.y + 45.0f;

            if (showDmaConnectionHint)
            {
                DrawRadarSubText(centerScreen.x, centerScreen.y + 42.0f, {1, 1, 1, 1}, "Connect from Settings menu -->");
            }

            DrawRadarSubText(centerScreen.x, statusTextY, {1, 1, 1, 1}, globals::radarSubText.c_str());

            setCurrentMapSpecs = false;

            if (radarFont != nullptr)
                ImGui::PopFont();
        }
        else
        {
            // consider in raid? render what we only have access to in raid!
            uiWidgets::ensureSelectedMapLoaded();
            uiWidgets::renderMapDetails();

            ImFont* radarFont = GetSelectedRadarFont();
            if (radarFont != nullptr)
                ImGui::PushFont(radarFont);

            // render what we want on map as runRadar is true
            drawExfils();
            drawGrenades();
            drawTripwires();
            drawLoot();
            drawQuests();

            // Player markers and their labels must remain above every map entity.
            drawLocalPlayer();
            drawPlayers();

            if (radarFont != nullptr)
                ImGui::PopFont();

            renderRadarPlayerCounts();

            if (!radarGlobals::minimalView)
                g_AimViewWidget.Render((ImVec2&)espGlobals::gameRes);
        }

        const bool raidWidgetsAvailable = appGlobals::runRadar.load(std::memory_order_acquire) && appGlobals::runThreads.load(std::memory_order_acquire);
        if (raidWidgetsAvailable)
        {
            drawWidgetPlayers();
            drawWidgetExfils();
            drawWidgetTopLoot();
            renderLeftIcons();
        }

        renderMenuIcons();
        renderBottomInfo();
        renderRosterMismatchWarning();
        renderRadarNotice();
        RenderHolidaySleigh();
    }
    ImGui::End();
}

static void renderVersionMismatchNotice()
{
    if (!globals::showVersionMismatchWarning)
        return;

    const ImGuiViewport* viewport = ImGui::GetMainViewport();

    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_Appearing);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings;

    if (ImGui::Begin("Version notice###VersionMismatchNotice", &globals::showVersionMismatchWarning, flags))
    {
        if (ImGui::IsWindowAppearing())
            ImGui::SetWindowFocus();

        ImGui::TextWrapped("Application version outdated");
        ImGui::Spacing();
        ImGui::Text("Installed version: %s", globals::appVersion.c_str());
        ImGui::Text("Latest version:  %s", globals::latestAppVersion.c_str());
        ImGui::Spacing();
        ImGui::TextWrapped("You can continue using this version. Updating is recommended.");
        ImGui::Spacing();

        if (ImGui::Button("Continue", ImVec2(120.0f, 0.0f)))
            globals::showVersionMismatchWarning = false;
    }
    ImGui::End();
}

static void load_styles()
{
    ImVec4* colors = ImGui::GetStyle().Colors;
    // Compact charcoal theme: neutral input boxes, red accents, and no green.
    colors[ImGuiCol_Text] = ImVec4(0.91f, 0.91f, 0.89f, 1.00f);
    colors[ImGuiCol_TextDisabled] = ImVec4(0.48f, 0.48f, 0.46f, 1.00f);
    colors[ImGuiCol_WindowBg] = ImVec4(0.045f, 0.050f, 0.055f, 1.00f);
    colors[ImGuiCol_ChildBg] = ImVec4(0.065f, 0.070f, 0.075f, 0.96f);
    colors[ImGuiCol_PopupBg] = ImVec4(0.090f, 0.095f, 0.100f, 1.00f);
    colors[ImGuiCol_Border] = ImVec4(0.28f, 0.29f, 0.29f, 0.82f);
    colors[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_FrameBg] = ImVec4(0.26f, 0.27f, 0.27f, 1.00f);
    colors[ImGuiCol_FrameBgHovered] = ImVec4(0.34f, 0.35f, 0.35f, 1.00f);
    colors[ImGuiCol_FrameBgActive] = ImVec4(0.40f, 0.40f, 0.39f, 1.00f);
    colors[ImGuiCol_TitleBg] = ImVec4(0.070f, 0.075f, 0.080f, 1.00f);
    colors[ImGuiCol_TitleBgActive] = ImVec4(0.105f, 0.045f, 0.050f, 1.00f);
    colors[ImGuiCol_MenuBarBg] = ImVec4(0.090f, 0.095f, 0.100f, 1.00f);
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0.035f, 0.040f, 0.045f, 1.00f);
    colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.30f, 0.31f, 0.31f, 1.00f);
    colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.43f, 0.43f, 0.42f, 1.00f);
    colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.56f, 0.14f, 0.17f, 1.00f);
    colors[ImGuiCol_CheckMark] = ImVec4(0.95f, 0.19f, 0.23f, 1.00f);
    colors[ImGuiCol_SliderGrab] = ImVec4(0.73f, 0.16f, 0.19f, 1.00f);
    colors[ImGuiCol_SliderGrabActive] = ImVec4(1.00f, 0.30f, 0.33f, 1.00f);
    colors[ImGuiCol_Button] = ImVec4(0.16f, 0.17f, 0.18f, 1.00f);
    colors[ImGuiCol_ButtonHovered] = ImVec4(0.43f, 0.10f, 0.13f, 1.00f);
    colors[ImGuiCol_ButtonActive] = ImVec4(0.72f, 0.13f, 0.16f, 1.00f);
    colors[ImGuiCol_Header] = ImVec4(0.36f, 0.08f, 0.11f, 0.90f);
    colors[ImGuiCol_HeaderHovered] = ImVec4(0.53f, 0.12f, 0.15f, 1.00f);
    colors[ImGuiCol_HeaderActive] = ImVec4(0.72f, 0.14f, 0.17f, 1.00f);
    colors[ImGuiCol_Separator] = ImVec4(0.35f, 0.12f, 0.14f, 0.72f);
    colors[ImGuiCol_SeparatorHovered] = ImVec4(0.74f, 0.16f, 0.19f, 1.00f);
    colors[ImGuiCol_SeparatorActive] = ImVec4(0.94f, 0.22f, 0.25f, 1.00f);
    colors[ImGuiCol_ResizeGrip] = ImVec4(0.48f, 0.12f, 0.15f, 0.58f);
    colors[ImGuiCol_ResizeGripHovered] = ImVec4(0.70f, 0.16f, 0.19f, 0.82f);
    colors[ImGuiCol_ResizeGripActive] = ImVec4(0.94f, 0.22f, 0.25f, 1.00f);
    colors[ImGuiCol_Tab] = ImVec4(0.12f, 0.13f, 0.14f, 1.00f);
    colors[ImGuiCol_TabHovered] = ImVec4(0.48f, 0.11f, 0.14f, 1.00f);
    colors[ImGuiCol_TabActive] = ImVec4(0.62f, 0.13f, 0.16f, 1.00f);
    colors[ImGuiCol_TabUnfocused] = ImVec4(0.10f, 0.11f, 0.12f, 1.00f);
    colors[ImGuiCol_TabUnfocusedActive] = ImVec4(0.38f, 0.09f, 0.12f, 1.00f);
    colors[ImGuiCol_PlotLines] = ImVec4(0.88f, 0.20f, 0.23f, 1.00f);
    colors[ImGuiCol_PlotHistogram] = ImVec4(0.88f, 0.20f, 0.23f, 1.00f);
    colors[ImGuiCol_TextSelectedBg] = ImVec4(0.66f, 0.13f, 0.16f, 0.68f);
    colors[ImGuiCol_NavHighlight] = ImVec4(0.94f, 0.22f, 0.25f, 1.00f);
    colors[ImGuiCol_TableHeaderBg] = ImVec4(0.16f, 0.17f, 0.18f, 1.00f);
    colors[ImGuiCol_TableBorderStrong] = ImVec4(0.30f, 0.31f, 0.31f, 0.82f);
    colors[ImGuiCol_TableBorderLight] = ImVec4(0.20f, 0.21f, 0.22f, 0.82f);
    colors[ImGuiCol_TableRowBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_TableRowBgAlt] = ImVec4(0.11f, 0.12f, 0.13f, 0.52f);
    colors[ImGuiCol_ModalWindowDimBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.64f);

    ImGuiStyle* style = &ImGui::GetStyle();
    {
        style->WindowPadding = ImVec2(8, 8);
        style->WindowBorderSize = 1.f;
        style->WindowRounding = 2.f;
        style->ChildRounding = 1.f;
        style->ChildBorderSize = 1.f;
        style->PopupRounding = 1.f;

        style->FramePadding = ImVec2(6, 3);
        style->FrameRounding = 1.f;
        style->FrameBorderSize = 1.f;
        style->ItemSpacing = ImVec2(8, 4);
        style->ItemInnerSpacing = ImVec2(6, 4);
        style->CellPadding = ImVec2(6, 4);
        style->ScrollbarSize = 10.f;
        style->ScrollbarRounding = 1.f;
        style->GrabMinSize = 9.f;
        style->GrabRounding = 1.f;
        style->TabRounding = 1.f;
    }
}

bool renderThread()
{
    bool done = false;
    bool doOnce = false;

    // Create application window
    // ImGui_ImplWin32_EnableDpiAwareness();
    std::wstring windowTitle = L"MeatyEFT - " + std::wstring(globals::appVersion.begin(), globals::appVersion.end());

    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0L, 0L, GetModuleHandle(nullptr), nullptr, nullptr, nullptr, nullptr, windowTitle.c_str(), nullptr};
    wc.hIcon = static_cast<HICON>(::LoadImageW(wc.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, ::GetSystemMetrics(SM_CXICON),
                                               ::GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(::LoadImageW(wc.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, ::GetSystemMetrics(SM_CXSMICON),
                                                 ::GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    ::RegisterClassExW(&wc);
    HWND hwnd = ::CreateWindowW(wc.lpszClassName, windowTitle.c_str(), WS_OVERLAPPEDWINDOW, 100, 100, 1280, 800, nullptr, nullptr, wc.hInstance, nullptr);

    // Initialize Direct3D
    if (!CreateDeviceD3D(hwnd))
    {
        CleanupDeviceD3D();
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }

    // Show the window
    ApplyRadarWindowSettings(hwnd);
    ::UpdateWindow(hwnd);

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    (void)io;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard; // Enable Keyboard Controls
    // io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;      // Enable Gamepad Controls
    // io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;         // Enable Docking
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable; // Enable Multi-Viewport / Platform Windows
    // io.ConfigViewportsNoAutoMerge = true;
    // io.ConfigViewportsNoTaskBarIcon = true;

    io.IniFilename = "INImeatyEFT.ini";

    // Setup Dear ImGui style
    ImGui::StyleColorsDark();
    // ImGui::StyleColorsLight();

    // When viewports are enabled we tweak WindowRounding/WindowBg so platform windows can look identical to regular ones.
    ImGuiStyle& style = ImGui::GetStyle();
    if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
    {
        style.WindowRounding = 0.0f;
        style.Colors[ImGuiCol_WindowBg].w = 1.0f;
    }

    if (!doOnce)
    {
        load_styles();
        doOnce = true;
    }

    // Setup Platform/Renderer backends
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX9_Init(g_pd3dDevice);

    // Load Fonts
    // - If no fonts are loaded, dear imgui will use the default font. You can also load multiple fonts and use ImGui::PushFont()/PopFont() to select them.
    // - AddFontFromFileTTF() will return the ImFont* so you can store it if you need to select the font among multiple.
    // - If the file cannot be loaded, the function will return a nullptr. Please handle those errors in your application (e.g. use an assertion, or display an
    // error and quit).
    // - The fonts will be rasterized at a given size (w/ oversampling) and stored into a texture when calling ImFontAtlas::Build()/GetTexDataAsXXXX(), which
    // ImGui_ImplXXXX_NewFrame below will call.
    // - Use '#define IMGUI_ENABLE_FREETYPE' in your imconfig file to use Freetype for higher quality font rendering.
    // - Read 'docs/FONTS.md' for more instructions and details.
    // - Remember that in C/C++ if you want to include a backslash \ in a string literal you need to write a double backslash \\ !
    // io.Fonts->AddFontDefault();
    // io.Fonts->AddFontFromFileTTF("c:\\Windows\\Fonts\\segoeui.ttf", 18.0f);
    // io.Fonts->AddFontFromFileTTF("../../misc/fonts/DroidSans.ttf", 16.0f);
    // io.Fonts->AddFontFromFileTTF("../../misc/fonts/Roboto-Medium.ttf", 16.0f);
    // io.Fonts->AddFontFromFileTTF("../../misc/fonts/Cousine-Regular.ttf", 15.0f);
    // ImFont* font = io.Fonts->AddFontFromFileTTF("c:\\Windows\\Fonts\\ArialUni.ttf", 18.0f, nullptr, io.Fonts->GetGlyphRangesJapanese());
    // IM_ASSERT(font != nullptr);

    // ImFont* font = io.Fonts->AddFontFromFileTTF("c:\\Windows\\Fonts\\Calibri.ttf", 12.0f, NULL, io.Fonts->GetGlyphRangesDefault());

    // Other Fonts
    // io.Fonts->AddFontFromMemoryTTF((void*)Font, sizeof(Font), 16.0f, NULL, io.Fonts->GetGlyphRangesJapanese());
    io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 17.0f, NULL, io.Fonts->GetGlyphRangesCyrillic());

    // Font Awesome 7 Free (solid). Legacy ICON_FK_* names are mapped in
    // IconsFontAwesomeCompat.h so radar markers retain their established glyphs.
    float iconFontSize = 17.f;
    static const ImWchar icons_ranges[] = {ICON_MIN_FA, ICON_MAX_16_FA, 0};
    ImFontConfig icons_config;
    icons_config.MergeMode = true;
    icons_config.PixelSnapH = true;
    if (!io.Fonts->AddFontFromFileTTF(FONT_ICON_FILE_NAME_FAS, iconFontSize, &icons_config, icons_ranges))
    {
        LOGS.logError("Unable to load Font Awesome 7 from " FONT_ICON_FILE_NAME_FAS);
    }

    const char* const radarFontPaths[RadarFontFamilyCount][RadarFontWeightCount] = {{"C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\segoeuib.ttf"},
                                                                                    {"C:\\Windows\\Fonts\\arial.ttf", "C:\\Windows\\Fonts\\arialbd.ttf"},
                                                                                    {"C:\\Windows\\Fonts\\tahoma.ttf", "C:\\Windows\\Fonts\\tahomabd.ttf"}};

    for (int familyIndex = 0; familyIndex < RadarFontFamilyCount; ++familyIndex)
    {
        for (int weightIndex = 0; weightIndex < RadarFontWeightCount; ++weightIndex)
        {
            ImFont* const radarFont =
                io.Fonts->AddFontFromFileTTF(radarFontPaths[familyIndex][weightIndex], RadarFontSize, NULL, io.Fonts->GetGlyphRangesCyrillic());
            radarFonts[familyIndex][weightIndex] = radarFont;

            if (radarFont == nullptr)
            {
                LOGS.logError("Unable to load radar font from " + std::string(radarFontPaths[familyIndex][weightIndex]));
                continue;
            }

            ImFontConfig radarIconsConfig;
            radarIconsConfig.MergeMode = true;
            radarIconsConfig.PixelSnapH = true;
            radarIconsConfig.DstFont = radarFont;
            if (!io.Fonts->AddFontFromFileTTF(FONT_ICON_FILE_NAME_FAS, RadarFontSize, &radarIconsConfig, icons_ranges))
            {
                LOGS.logError("Unable to merge Font Awesome 7 into radar font " + std::string(RadarFontNames[familyIndex]));
            }
        }
    }

    if (!LoadHolidaySleighAnimation())
        LOGS.logWarn("Unable to load the holiday sleigh animation");

    // IM_ASSERT(font != nullptr);

    // Our state
    ImVec4 clear_color = ImVec4(0.0f, 0.0f, 0.0f, 1.00f);

    // Main loop

    while (!done)
    {
        const auto radarFrameStart = std::chrono::steady_clock::now();

        // Poll and handle messages (inputs, window resize, etc.)
        // See the WndProc() function below for our to dispatch events to the Win32 backend.
        MSG msg;
        while (::PeekMessage(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessage(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;

        // Handle lost D3D9 device
        if (g_DeviceLost)
        {
            HRESULT hr = g_pd3dDevice->TestCooperativeLevel();
            if (hr == D3DERR_DEVICELOST)
            {
                ::Sleep(10);
                continue;
            }
            if (hr == D3DERR_DEVICENOTRESET)
                ResetDevice();
            g_DeviceLost = false;
        }

        // Handle window resize (we don't resize directly in the WM_SIZE handler)
        if (g_ResizeWidth != 0 && g_ResizeHeight != 0)
        {
            g_d3dpp.BackBufferWidth = g_ResizeWidth;
            g_d3dpp.BackBufferHeight = g_ResizeHeight;
            g_ResizeWidth = g_ResizeHeight = 0;
            ResetDevice();
        }

        // Start the Dear ImGui frame
        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        webRadar.PublishFrame();

        UpdateGymDiagnostics();

        // Our app function for rendering whats on screen
        renderMainScreen();
        renderVersionMismatchNotice();

        // Rendering
        ImGui::EndFrame();

        ImGui::GetIO().FontGlobalScale = globals::appTextScale;

        g_pd3dDevice->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
        g_pd3dDevice->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        g_pd3dDevice->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        g_pd3dDevice->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        D3DCOLOR clear_col_dx = D3DCOLOR_RGBA((int)(clear_color.x * clear_color.w * 255.0f), (int)(clear_color.y * clear_color.w * 255.0f),
                                              (int)(clear_color.z * clear_color.w * 255.0f), (int)(clear_color.w * 255.0f));
        g_pd3dDevice->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, clear_col_dx, 1.0f, 0);
        if (g_pd3dDevice->BeginScene() >= 0)
        {
            ImGui::Render();

            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());

            g_pd3dDevice->EndScene();
        }

        // Update and Render additional Platform Windows
        if (io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable)
        {
            ImGui::UpdatePlatformWindows();
            ImGui::RenderPlatformWindowsDefault();
        }

        HRESULT result = g_pd3dDevice->Present(nullptr, nullptr, nullptr, nullptr);
        if (result == D3DERR_DEVICELOST)
            g_DeviceLost = true;

        const double radarFpsLimit = std::clamp(static_cast<double>(globals::appRadarMaxFPS), 15.0, 240.0);
        const auto radarFrameDuration = std::chrono::duration<double>(1.0 / radarFpsLimit);

        std::this_thread::sleep_until(radarFrameStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(radarFrameDuration));
    }

    GYM.Stop();

    // Cleanup
    ReleaseHolidaySleighAnimation();
    ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);

    return 0;
}

// Helper functions
bool CreateDeviceD3D(HWND hWnd)
{
    if ((g_pD3D = Direct3DCreate9(D3D_SDK_VERSION)) == nullptr)
        return false;

    // Create the D3DDevice
    ZeroMemory(&g_d3dpp, sizeof(g_d3dpp));
    g_d3dpp.Windowed = TRUE;
    g_d3dpp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    g_d3dpp.BackBufferFormat = D3DFMT_UNKNOWN; // Need to use an explicit format with alpha if needing per-pixel alpha composition.
    g_d3dpp.EnableAutoDepthStencil = TRUE;
    g_d3dpp.AutoDepthStencilFormat = D3DFMT_D16;
    g_d3dpp.PresentationInterval = D3DPRESENT_INTERVAL_ONE; // Present with vsync
    // g_d3dpp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;   // Present without vsync, maximum unthrottled framerate
    if (g_pD3D->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hWnd, D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &g_d3dpp, &g_pd3dDevice) <
        0)
        return false;

    return true;
}

void CleanupDeviceD3D()
{
    if (g_pd3dDevice)
    {
        g_pd3dDevice->Release();
        g_pd3dDevice = nullptr;
    }
    if (g_pD3D)
    {
        g_pD3D->Release();
        g_pD3D = nullptr;
    }
}

void ResetDevice()
{
    ImGui_ImplDX9_InvalidateDeviceObjects();
    HRESULT hr = g_pd3dDevice->Reset(&g_d3dpp);
    if (hr == D3DERR_INVALIDCALL)
        IM_ASSERT(0);
    ImGui_ImplDX9_CreateDeviceObjects();
}

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0 // From Windows SDK 8.1+ headers
#endif

// Forward declare message handler from imgui_impl_win32.cpp
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Win32 message handler
// You can read the io.WantCaptureMouse, io.WantCaptureKeyboard flags to tell if dear imgui wants to use your inputs.
// - When io.WantCaptureMouse is true, do not dispatch mouse input data to your main application, or clear/overwrite your copy of the mouse data.
// - When io.WantCaptureKeyboard is true, do not dispatch keyboard input data to your main application, or clear/overwrite your copy of the keyboard data.
// Generally you may always pass all inputs to dear imgui, and hide them from your application based on those two flags.
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg)
    {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED)
            return 0;
        g_ResizeWidth = (UINT)LOWORD(lParam); // Queue resize
        g_ResizeHeight = (UINT)HIWORD(lParam);
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) // Disable ALT application menu
            return 0;
        break;
    case WM_DESTROY:
        ::PostQuitMessage(0);
        return 0;
    case WM_DPICHANGED:
        if (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_DpiEnableScaleViewports)
        {
            // const int dpi = HIWORD(wParam);
            // printf("WM_DPICHANGED to %d (%.0f%%)\n", dpi, (float)dpi / 96.0f * 100.0f);
            const RECT* suggested_rect = (RECT*)lParam;
            ::SetWindowPos(hWnd, nullptr, suggested_rect->left, suggested_rect->top, suggested_rect->right - suggested_rect->left,
                           suggested_rect->bottom - suggested_rect->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        break;
    }
    return ::DefWindowProcW(hWnd, msg, wParam, lParam);
}
