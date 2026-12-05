#include "HideoutOverview.h"
#include "Gym.h"

#include "../../SDK/EftOffsets.h"
#include "../../../Core/Utilities.h"
#include "../../../memory/Memory.h"
#include "../../../memory/ScatterReadBatch.h"
#include "../../../Web/TarkovDev/TarkovDevClient.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_set>

HideoutOverview HIDEOUT_OVERVIEW;

namespace
{
    constexpr DmaCacheMode kReadMode = DmaCacheMode::Uncached;
    constexpr bool kWriteDebugFiles = false;
    constexpr std::int32_t kMaxAreas = 128;
    constexpr std::int32_t kMaxLevels = 32;
    constexpr std::int32_t kMaxRequirements = 128;
    constexpr std::size_t kMaxDiagnosticLines = 512;

#pragma pack(push, 8)
    struct DictionaryEntry
    {
        std::int32_t hashCode{};
        std::int32_t next{};
        std::int32_t key{};
        std::int32_t padding{};
        std::uint64_t value{};
    };
#pragma pack(pop)

    static_assert(sizeof(DictionaryEntry) == 0x18);

    bool ContainsInsensitive(const std::string& value, const char* token)
    {
        std::string lowerValue = value;
        std::string lowerToken = token;
        std::transform(lowerValue.begin(), lowerValue.end(), lowerValue.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::transform(lowerToken.begin(), lowerToken.end(), lowerToken.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lowerValue.find(lowerToken) != std::string::npos;
    }

    HideoutRequirementKind ClassifyRequirement(const std::string& className)
    {
        if (ContainsInsensitive(className, "Tool")) return HideoutRequirementKind::Tool;
        if (ContainsInsensitive(className, "Item")) return HideoutRequirementKind::Item;
        if (ContainsInsensitive(className, "Area")) return HideoutRequirementKind::Area;
        if (ContainsInsensitive(className, "Skill")) return HideoutRequirementKind::Skill;
        if (ContainsInsensitive(className, "Loyalty")) return HideoutRequirementKind::TraderLoyalty;
        if (ContainsInsensitive(className, "Trader")) return HideoutRequirementKind::TraderUnlock;
        if (ContainsInsensitive(className, "Quest")) return HideoutRequirementKind::QuestComplete;
        if (ContainsInsensitive(className, "Health")) return HideoutRequirementKind::Health;
        if (ContainsInsensitive(className, "BodyPart")) return HideoutRequirementKind::BodyPartBuff;
        if (ContainsInsensitive(className, "Version")) return HideoutRequirementKind::GameVersion;
        if (ContainsInsensitive(className, "Resource")) return HideoutRequirementKind::Resource;
        return HideoutRequirementKind::Unknown;
    }

    std::string ReadManagedString(std::uint64_t fieldAddress)
    {
        std::uint64_t stringObject = 0;
        if (!mem.TryRead(fieldAddress, stringObject, kReadMode) || !Utils::valid_pointer(stringObject))
            return {};
        return mem.readUnityString(stringObject, 128, kReadMode);
    }

    bool IsReadyStatus(std::int32_t status)
    {
        return status == 2 || status == 4 || status == 6 || status == 8;
    }

    bool SaveIl2CppLog(std::uint64_t scanSerial, const std::string& contents, std::string& outputPath, std::string& error)
    {
        std::error_code fileError;
        const std::filesystem::path directory = std::filesystem::current_path(fileError) / "logs";
        if (fileError)
        {
            error = "Could not resolve the current working directory: " + fileError.message();
            return false;
        }
        std::filesystem::create_directories(directory, fileError);
        if (fileError)
        {
            error = "Could not create logs directory: " + fileError.message();
            return false;
        }

        const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const std::filesystem::path path = directory /
            ("hideout_il2cpp_scan_" + std::to_string(timestamp) + "_" + std::to_string(scanSerial) + ".txt");
        std::ofstream output(path, std::ios::out | std::ios::trunc);
        if (!output.is_open())
        {
            error = "Could not open IL2CPP log for writing.";
            return false;
        }
        output << contents;
        output.flush();
        if (!output.good())
        {
            error = "Writing the IL2CPP log failed.";
            return false;
        }
        outputPath = path.string();
        return true;
    }

    bool IsHideoutControllerClass(std::uint64_t klass)
    {
        std::uint64_t namePointer = 0;
        std::uint64_t namespacePointer = 0;
        return Utils::valid_pointer(klass) &&
            mem.TryRead(klass + sdk::Runtime::Il2CppClassLayout::Name, namePointer, kReadMode) &&
            mem.TryRead(klass + sdk::Runtime::Il2CppClassLayout::Namespace, namespacePointer, kReadMode) &&
            Utils::valid_pointer(namePointer) && Utils::valid_pointer(namespacePointer) &&
            mem.readString(namePointer, 64, kReadMode) == "HideoutController" &&
            mem.readString(namespacePointer, 64, kReadMode) == "EFT.Hideout";
    }

    std::uint64_t FindHideoutControllerClass(std::string& method, std::size_t& inspected)
    {
        method = "unavailable";
        inspected = 0;
        const TarkovPointerSnapshot pointers = mem.GetTarkovPointerSnapshot();
        std::uint64_t table = 0;
        if (!Utils::valid_pointer(pointers.gameAssemblyBase) || sdk::Runtime::TypeInfoTableRva == 0 ||
            !mem.TryRead(pointers.gameAssemblyBase + sdk::Runtime::TypeInfoTableRva, table, kReadMode) ||
            !Utils::valid_pointer(table))
            return 0;

        if (sdk::HideoutController::TypeIndex < 65536)
        {
            std::uint64_t configuredClass = 0;
            if (mem.TryRead(table + sdk::HideoutController::TypeIndex * sizeof(std::uint64_t), configuredClass, kReadMode) &&
                IsHideoutControllerClass(configuredClass))
            {
                method = "validated configured type index";
                inspected = 1;
                return configuredClass;
            }
        }

        method = "class name and namespace table scan";
        constexpr std::size_t kChunkEntries = 256;
        constexpr std::size_t kMaximumEntries = 65536;
        std::vector<std::uint64_t> classes(kChunkEntries);
        std::size_t failedChunks = 0;
        for (std::size_t offset = 0; offset < kMaximumEntries; offset += kChunkEntries)
        {
            std::fill(classes.begin(), classes.end(), 0);
            if (!mem.Read(table + offset * sizeof(std::uint64_t), classes.data(),
                          classes.size() * sizeof(std::uint64_t), kReadMode, "Hideout IL2CPP type table"))
            {
                if (++failedChunks >= 16)
                    break;
                continue;
            }
            failedChunks = 0;
            for (const std::uint64_t klass : classes)
            {
                ++inspected;
                if (IsHideoutControllerClass(klass))
                    return klass;
            }
        }
        return 0;
    }

    BOOL FilterControllerSearchVad(VMMDLL_MEM_SEARCH_CONTEXT*, PVMMDLL_MAP_PTEENTRY, PVMMDLL_MAP_VADENTRY vad)
    {
        return !vad || vad->fPrivateMemory || vad->fHeap;
    }

    std::uint64_t SearchControllerInstances(std::uint64_t expectedClass, std::uint64_t areasOffset,
                                             std::size_t& classHits, std::size_t& validDictionaries)
    {
        classHits = 0;
        validDictionaries = 0;
        const DWORD processId = mem.GetConnectionStats().processId;
        if (!Utils::valid_pointer(expectedClass) || !mem.vHandle || !processId)
            return 0;

        VMMDLL_MEM_SEARCH_CONTEXT_SEARCHENTRY searchEntry{};
        searchEntry.cbAlign = sizeof(std::uint64_t);
        searchEntry.cb = sizeof(std::uint64_t);
        std::memcpy(searchEntry.pb, &expectedClass, sizeof(expectedClass));

        VMMDLL_MEM_SEARCH_CONTEXT search{};
        search.dwVersion = VMMDLL_MEM_SEARCH_VERSION;
        search.cSearch = 1;
        search.pSearch = &searchEntry;
        search.cMaxResult = 4096;
        search.fForceVAD = TRUE;
        search.pfnFilterOptCB = FilterControllerSearchVad;
        QWORD* hits = nullptr;
        DWORD hitCount = 0;
        const BOOL searched = VMMDLL_MemSearch(mem.vHandle, processId, &search, &hits, &hitCount);
        if (!searched || !hits)
        {
            if (hits)
                VMMDLL_MemFree(hits);
            return 0;
        }

        classHits = hitCount;
        std::uint64_t result = 0;
        for (DWORD index = 0; index < hitCount; ++index)
        {
            const std::uint64_t candidate = hits[index];
            std::uint64_t observedClass = 0;
            std::uint64_t dictionary = 0;
            std::uint64_t entries = 0;
            std::int32_t count = 0;
            if (!Utils::valid_pointer(candidate))
                continue;
            ScatterReadBatch candidateRead(mem, kReadMode, "Hideout controller candidate");
            if (!candidateRead.Add(candidate, observedClass) || !candidateRead.Add(candidate + areasOffset, dictionary) ||
                !candidateRead.Execute() || observedClass != expectedClass || !Utils::valid_pointer(dictionary))
                continue;
            ScatterReadBatch dictionaryRead(mem, kReadMode, "Hideout candidate dictionary");
            if (!dictionaryRead.Add(dictionary + 0x18, entries) || !dictionaryRead.Add(dictionary + 0x20, count) ||
                !dictionaryRead.Execute() || !Utils::valid_pointer(entries) || count < 20 || count > kMaxAreas)
                continue;

            std::vector<DictionaryEntry> areaEntries(static_cast<std::size_t>(count));
            if (!mem.Read(entries + 0x20, areaEntries.data(), areaEntries.size() * sizeof(DictionaryEntry),
                          kReadMode, "Hideout controller candidate areas"))
                continue;
            std::unordered_set<std::int32_t> areaTypes;
            for (const DictionaryEntry& entry : areaEntries)
                if (entry.hashCode >= 0 && entry.key >= 0 && entry.key < 128 && Utils::valid_pointer(entry.value))
                    areaTypes.emplace(entry.key);
            if (areaTypes.size() < 20)
                continue;

            ++validDictionaries;
            result = candidate;
            break;
        }
        VMMDLL_MemFree(hits);
        return result;
    }
}

const char* HideoutAreaName(std::int32_t areaType)
{
    static const char* const names[] = {
        "Vents", "Security", "Lavatory", "Stash", "Generator", "Heating", "Water Collector", "Medstation", "Nutrition Unit", "Rest Space",
        "Workbench", "Intelligence Center", "Shooting Range", "Library", "Scav Case", "Illumination", "Hall of Fame", "Air Filtering Unit",
        "Solar Power", "Booze Generator", "Bitcoin Farm", "Christmas Tree", "Defective Wall", "Gym", "Weapon Rack", "Secondary Weapon Rack",
        "Gear Rack", "Cultist Circle"
    };
    if (areaType < 0 || areaType >= static_cast<std::int32_t>(std::size(names)))
        return "Unknown Zone";
    return names[areaType];
}

const char* HideoutAreaStatusName(std::int32_t status)
{
    static const char* const names[] = {
        "Not Set", "Locked to Construct", "Ready to Construct", "Constructing", "Ready to Install", "Locked to Upgrade", "Ready to Upgrade",
        "Upgrading", "Ready to Install", "Max Level", "Auto Upgrading"
    };
    if (status < 0 || status >= static_cast<std::int32_t>(std::size(names)))
        return "Unknown";
    return names[status];
}

const char* HideoutRequirementKindName(HideoutRequirementKind kind)
{
    switch (kind)
    {
    case HideoutRequirementKind::Area: return "Zone";
    case HideoutRequirementKind::Item: return "Item";
    case HideoutRequirementKind::TraderUnlock: return "Trader";
    case HideoutRequirementKind::TraderLoyalty: return "Trader loyalty";
    case HideoutRequirementKind::Skill: return "Skill";
    case HideoutRequirementKind::Resource: return "Resource";
    case HideoutRequirementKind::Tool: return "Tool";
    case HideoutRequirementKind::QuestComplete: return "Quest";
    case HideoutRequirementKind::Health: return "Health";
    case HideoutRequirementKind::BodyPartBuff: return "Body part";
    case HideoutRequirementKind::GameVersion: return "Game version";
    default: return "Unknown";
    }
}

HideoutOverview::~HideoutOverview()
{
    Stop();
}

void HideoutOverview::Configure(bool inRaid, bool dmaReady)
{
    const bool oldInRaid = inRaid_.exchange(inRaid, std::memory_order_acq_rel);
    const bool oldDmaReady = dmaReady_.exchange(dmaReady, std::memory_order_acq_rel);
    if (oldInRaid != inRaid || oldDmaReady != dmaReady)
    {
        contextSerial_.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lock(snapshotMutex_);
        if (snapshot_.state == HideoutScanState::Queued || snapshot_.state == HideoutScanState::Scanning)
        {
            snapshot_.state = HideoutScanState::Unavailable;
            snapshot_.message = inRaid ? "Scan cancelled because a raid became active." : !dmaReady ? "Scan cancelled because DMA became unavailable." : "Scan context changed; press Scan Hideout to retry.";
            GYM.SetOverviewScanActive(false);
        }
    }
}

void HideoutOverview::RequestScan()
{
    GYM.SetOverviewScanActive(true);
    const std::uint64_t request = requestSerial_.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard<std::mutex> lock(snapshotMutex_);
        snapshot_.state = HideoutScanState::Queued;
        snapshot_.message = "Hideout scan queued...";
        snapshot_.scanSerial = request;
    }

    std::lock_guard<std::mutex> workerLock(workerMutex_);
    if (!worker_.joinable())
        worker_ = std::jthread([this](std::stop_token stopToken) { WorkerLoop(stopToken); });
}

void HideoutOverview::Stop()
{
    GYM.SetOverviewScanActive(false);
    std::jthread worker;
    {
        std::lock_guard<std::mutex> workerLock(workerMutex_);
        if (!worker_.joinable())
            return;
        worker = std::move(worker_);
    }
    worker.request_stop();
}

HideoutOverviewSnapshot HideoutOverview::GetSnapshot() const
{
    std::lock_guard<std::mutex> lock(snapshotMutex_);
    return snapshot_;
}

std::vector<std::string> HideoutOverview::GetNeededItemIds() const
{
    const std::vector<HideoutNeededItem> selectedItems = GetSelectedNeededItems();
    std::vector<std::string> ids;
    ids.reserve(selectedItems.size());
    for (const HideoutNeededItem& item : selectedItems)
    {
        if (!item.itemTemplateId.empty() && item.stillNeeded > 0)
            ids.push_back(item.itemTemplateId);
    }
    return ids;
}

std::vector<HideoutNeededItem> HideoutOverview::GetSelectedNeededItems() const
{
    std::lock_guard<std::mutex> lock(snapshotMutex_);
    std::map<std::string, HideoutNeededItem> selectedById;
    std::unordered_map<std::string, std::int32_t> marketPrices;
    marketPrices.reserve(snapshot_.neededItems.size());
    for (const HideoutNeededItem& item : snapshot_.neededItems)
        marketPrices.emplace(item.itemTemplateId, item.marketPrice);

    for (const HideoutZoneInfo& zone : snapshot_.zones)
    {
        if (!selectedAreaTypes_.contains(zone.areaType))
            continue;

        for (const HideoutRequirementInfo& requirement : zone.requirements)
        {
            if ((requirement.kind != HideoutRequirementKind::Item && requirement.kind != HideoutRequirementKind::Tool) || requirement.itemTemplateId.empty())
                continue;

            const std::int32_t stillNeeded = (std::max)(0, requirement.requiredCount - requirement.currentCount);
            if (stillNeeded <= 0)
                continue;

            HideoutNeededItem& item = selectedById[requirement.itemTemplateId];
            item.itemTemplateId = requirement.itemTemplateId;
            item.itemName = requirement.itemName;
            item.currentCount = (std::max)(item.currentCount, requirement.currentCount);
            item.requiredCount = (std::max)(item.requiredCount, requirement.requiredCount);
            item.stillNeeded = (std::max)(item.stillNeeded, stillNeeded);
            item.marketPrice = marketPrices[requirement.itemTemplateId];
            const std::string zoneName = HideoutAreaName(zone.areaType);
            if (std::find(item.zones.begin(), item.zones.end(), zoneName) == item.zones.end())
                item.zones.push_back(zoneName);
        }
    }

    std::vector<HideoutNeededItem> result;
    result.reserve(selectedById.size());
    for (auto& [id, item] : selectedById)
        result.push_back(std::move(item));
    std::sort(result.begin(), result.end(), [](const HideoutNeededItem& left, const HideoutNeededItem& right)
    {
        const std::int64_t leftValue = static_cast<std::int64_t>(left.stillNeeded) * left.marketPrice;
        const std::int64_t rightValue = static_cast<std::int64_t>(right.stillNeeded) * right.marketPrice;
        return leftValue != rightValue ? leftValue > rightValue : left.itemName < right.itemName;
    });
    return result;
}

std::vector<std::int32_t> HideoutOverview::GetSelectedAreaTypes() const
{
    std::lock_guard<std::mutex> lock(snapshotMutex_);
    std::vector<std::int32_t> result(selectedAreaTypes_.begin(), selectedAreaTypes_.end());
    std::sort(result.begin(), result.end());
    return result;
}

void HideoutOverview::SetAreaSelected(const std::int32_t areaType, const bool selected)
{
    std::lock_guard<std::mutex> lock(snapshotMutex_);
    if (selected)
        selectedAreaTypes_.insert(areaType);
    else
        selectedAreaTypes_.erase(areaType);
}

void HideoutOverview::WorkerLoop(std::stop_token stopToken)
{
    std::uint64_t handledRequest = 0;
    while (!stopToken.stop_requested())
    {
        const std::uint64_t request = requestSerial_.load(std::memory_order_acquire);
        if (request != 0 && request != handledRequest)
        {
            const std::uint64_t context = contextSerial_.load(std::memory_order_acquire);
            RunScan(request, context);
            handledRequest = request;
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

bool HideoutOverview::CanRead(std::uint64_t request, std::uint64_t context) const
{
    return requestSerial_.load(std::memory_order_acquire) == request && contextSerial_.load(std::memory_order_acquire) == context &&
           !inRaid_.load(std::memory_order_acquire) && dmaReady_.load(std::memory_order_acquire);
}

void HideoutOverview::Publish(HideoutOverviewSnapshot snapshot, std::uint64_t request)
{
    if (requestSerial_.load(std::memory_order_acquire) != request)
        return;
    const bool finished = snapshot.state != HideoutScanState::Queued && snapshot.state != HideoutScanState::Scanning;
    std::lock_guard<std::mutex> lock(snapshotMutex_);
    if (requestSerial_.load(std::memory_order_acquire) == request)
    {
        snapshot_ = std::move(snapshot);
        if (finished)
            GYM.SetOverviewScanActive(false);
    }
}

std::string HideoutOverview::ReadBehaviourClassName(std::uint64_t behaviour) const
{
    if (!Utils::valid_pointer(behaviour))
        return {};
    std::uint64_t klass = 0;
    std::uint64_t name = 0;
    if (!mem.TryRead(behaviour, klass, kReadMode) || !Utils::valid_pointer(klass) ||
        !mem.TryRead(klass + 0x10, name, kReadMode) || !Utils::valid_pointer(name))
    {
        return {};
    }
    return mem.readString(name, 96, kReadMode);
}

void HideoutOverview::RunScan(std::uint64_t request, std::uint64_t context)
{
    HideoutOverviewSnapshot result{};
    const auto addressText = [](const std::uint64_t address)
    {
        std::ostringstream stream;
        stream << "0x" << std::hex << std::uppercase << address;
        return stream.str();
    };
    const auto diagnostic = [&](std::string line)
    {
        if (result.diagnostics.size() < kMaxDiagnosticLines)
            result.diagnostics.push_back(std::move(line));
    };
    std::ostringstream il2cppLog;
    il2cppLog << "Hideout IL2CPP scan\nScan serial: " << request << '\n';
    bool il2cppLogWritten = false;
    const auto writeIl2CppLog = [&]()
    {
        if (!kWriteDebugFiles || il2cppLogWritten)
            return;
        std::string outputPath;
        std::string error;
        if (SaveIl2CppLog(request, il2cppLog.str(), outputPath, error))
            diagnostic("IL2CPP log saved: " + outputPath);
        else
            diagnostic("IL2CPP log failed: " + error);
        il2cppLogWritten = true;
    };

    result.state = HideoutScanState::Scanning;
    result.message = "Resolving HideoutController from IL2CPP metadata...";
    result.scanSerial = request;
    diagnostic("Scan #" + std::to_string(request) + " started (uncached DMA reads).");
    Publish(result, request);

    if (inRaid_.load(std::memory_order_acquire))
    {
        result.state = HideoutScanState::Unavailable;
        result.message = "Hideout scanning is disabled while a raid is active.";
        Publish(std::move(result), request);
        return;
    }
    if (!dmaReady_.load(std::memory_order_acquire))
    {
        result.state = HideoutScanState::Unavailable;
        result.message = "DMA or the game process is not ready.";
        Publish(std::move(result), request);
        return;
    }

    const auto started = std::chrono::steady_clock::now();
    if (!CanRead(request, context))
        return;

    result.message = "Refreshing DMA cache before IL2CPP scan...";
    Publish(result, request);
    const bool cacheRefreshOk = mem.RefreshAllCaches();
    diagnostic(std::string("DMA cache refresh: ") + (cacheRefreshOk ? "OK" : "FAILED"));
    if (!cacheRefreshOk)
    {
        result.state = HideoutScanState::Failed;
        result.message = "Could not refresh the DMA cache before scanning the Hideout.";
        Publish(std::move(result), request);
        return;
    }
    if (!CanRead(request, context))
        return;

    result.message = "Resolving HideoutController from IL2CPP metadata...";
    Publish(result, request);

    std::string classResolution;
    std::size_t inspectedClasses = 0;
    const std::uint64_t hideoutControllerClass = FindHideoutControllerClass(classResolution, inspectedClasses);
    il2cppLog << "Class resolution: " << classResolution << " inspected=" << inspectedClasses
              << " class=" << addressText(hideoutControllerClass)
              << " configuredTypeIndex=" << addressText(sdk::HideoutController::TypeIndex) << '\n';
    diagnostic("HideoutController class: " + addressText(hideoutControllerClass) + " via " + classResolution);
    if (!Utils::valid_pointer(hideoutControllerClass))
    {
        il2cppLog << "Status: HideoutController class was not resolved.\n";
        writeIl2CppLog();
        result.state = HideoutScanState::Failed;
        result.message = "Could not resolve the HideoutController IL2CPP class.";
        Publish(std::move(result), request);
        return;
    }

    result.message = "Searching for a live HideoutController instance...";
    Publish(result, request);
    std::size_t classHits = 0;
    std::size_t validDictionaries = 0;
    result.hideoutController = SearchControllerInstances(hideoutControllerClass, sdk::HideoutController::Areas,
                                                           classHits, validDictionaries);
    if (!CanRead(request, context))
        return;
    il2cppLog << "Instance search: classPointerHits=" << classHits
              << " validatedDictionaries=" << validDictionaries
              << " controller=" << addressText(result.hideoutController) << '\n';
    diagnostic("IL2CPP instance search: hits=" + std::to_string(classHits) +
               " validated=" + std::to_string(validDictionaries) +
               " controller=" + addressText(result.hideoutController));
    if (!Utils::valid_pointer(result.hideoutController))
    {
        il2cppLog << "Status: no live HideoutController with a valid _areas dictionary.\n";
        writeIl2CppLog();
        result.state = HideoutScanState::Failed;
        result.message = "No live HideoutController with a valid _areas dictionary was found.";
        Publish(std::move(result), request);
        return;
    }

    std::uint64_t dictionary = 0;
    std::int32_t dictionaryCount = 0;
    std::uint64_t entriesArray = 0;
    std::uint64_t observedControllerClass = 0;
    const bool controllerClassRead = mem.TryRead(result.hideoutController, observedControllerClass, kReadMode);
    const std::string observedControllerName = ReadBehaviourClassName(result.hideoutController);
    const std::uint64_t areasFieldAddress = result.hideoutController + sdk::HideoutController::Areas;
    const bool dictionaryRead = mem.TryRead(areasFieldAddress, dictionary, kReadMode);
    bool dictionaryCountRead = false;
    bool entriesArrayRead = false;
    if (Utils::valid_pointer(dictionary))
    {
        dictionaryCountRead = mem.TryRead(dictionary + 0x20, dictionaryCount, kReadMode);
        entriesArrayRead = mem.TryRead(dictionary + 0x18, entriesArray, kReadMode);
    }

    diagnostic("Controller validation: instance=" + addressText(result.hideoutController) +
               " classRead=" + (controllerClassRead ? "yes" : "no") +
               " observedClass=" + addressText(observedControllerClass) +
               " className=" + (observedControllerName.empty() ? std::string("<unreadable>") : observedControllerName));
    diagnostic("Areas field: offset=" + addressText(sdk::HideoutController::Areas) +
               " address=" + addressText(areasFieldAddress) +
               " read=" + (dictionaryRead ? "yes" : "no") +
               " dictionary=" + addressText(dictionary));
    diagnostic("Dictionary layout: countAddress=" + addressText(dictionary + 0x20) +
               " countRead=" + (dictionaryCountRead ? "yes" : "no") +
               " count=" + std::to_string(dictionaryCount) +
               " entriesAddress=" + addressText(dictionary + 0x18) +
               " entriesRead=" + (entriesArrayRead ? "yes" : "no") +
               " entries=" + addressText(entriesArray));

    result.areasDictionary = dictionary;
    il2cppLog << "Controller validation: instance=" << addressText(result.hideoutController)
              << " observedClass=" << addressText(observedControllerClass)
              << " classMatches=" << (observedControllerClass == hideoutControllerClass ? "yes" : "no") << '\n'
              << "_areas field: offset=" << addressText(sdk::HideoutController::Areas)
              << " address=" << addressText(areasFieldAddress)
              << " dictionary=" << addressText(dictionary)
              << " read=" << (dictionaryRead ? "yes" : "no") << '\n'
              << "Dictionary: count=" << dictionaryCount
              << " countRead=" << (dictionaryCountRead ? "yes" : "no")
              << " entries=" << addressText(entriesArray)
              << " entriesRead=" << (entriesArrayRead ? "yes" : "no") << '\n';
    writeIl2CppLog();
    const bool controllerIdentityValid = Utils::valid_pointer(hideoutControllerClass) &&
        observedControllerClass == hideoutControllerClass;
    if (!controllerIdentityValid ||
        !dictionaryRead || !Utils::valid_pointer(dictionary) ||
        !dictionaryCountRead || dictionaryCount <= 0 || dictionaryCount > kMaxAreas || !entriesArrayRead || !Utils::valid_pointer(entriesArray))
    {
        result.state = HideoutScanState::Failed;
        result.message = "HideoutController was found, but its area dictionary was not valid.";
        Publish(std::move(result), request);
        return;
    }

    result.dictionaryCount = dictionaryCount;
    result.message = "Reading zones and next-level requirements...";
    Publish(result, request);

    std::vector<DictionaryEntry> areaEntries(static_cast<std::size_t>(dictionaryCount));
    const std::uint64_t entriesDataAddress = entriesArray + 0x20;
    const std::size_t entriesDataSize = areaEntries.size() * sizeof(DictionaryEntry);
    const bool entriesDataRead = mem.Read(entriesDataAddress, areaEntries.data(), entriesDataSize, kReadMode, "Hideout area dictionary");
    diagnostic("Dictionary data: address=" + addressText(entriesDataAddress) +
               " bytes=" + std::to_string(entriesDataSize) +
               " read=" + (entriesDataRead ? "yes" : "no"));
    if (!entriesDataRead)
    {
        result.state = HideoutScanState::Failed;
        result.message = "Could not read the Hideout area dictionary entries.";
        Publish(std::move(result), request);
        return;
    }

    struct AreaReads { std::uint64_t data{}, levels{}; std::int32_t currentLevel{}, status{}; };
    std::vector<AreaReads> areaReads(areaEntries.size());
    ScatterReadBatch areaBatch(mem, kReadMode, "Hideout area pointers");
    for (std::size_t i = 0; i < areaEntries.size(); ++i)
    {
        const auto& entry = areaEntries[i];
        if (entry.hashCode >= 0 && entry.key >= 0 && entry.key <= 127 && Utils::valid_pointer(entry.value))
        {
            (void)areaBatch.Add(entry.value + sdk::HideoutArea::Data, areaReads[i].data);
            (void)areaBatch.Add(entry.value + sdk::HideoutArea::Levels, areaReads[i].levels);
        }
    }
    const bool areaBatchOk = areaBatch.Execute();
    if (!CanRead(request, context))
        return;
    ScatterReadBatch dataBatch(mem, kReadMode, "Hideout area data");
    if (areaBatchOk)
    {
        for (auto& area : areaReads)
            if (Utils::valid_pointer(area.data))
            {
                (void)dataBatch.Add(area.data + sdk::HideoutAreaData::CurrentLevel, area.currentLevel);
                (void)dataBatch.Add(area.data + sdk::HideoutAreaData::Status, area.status);
            }
    }
    const bool dataBatchOk = areaBatchOk && dataBatch.Execute();
    if (!CanRead(request, context))
        return;

    std::unordered_set<std::int32_t> seenAreas;
    for (std::size_t areaIndex = 0; areaIndex < areaEntries.size(); ++areaIndex)
    {
        const DictionaryEntry& entry = areaEntries[areaIndex];
        if (!CanRead(request, context))
            return;
        if (entry.hashCode < 0 || entry.key < 0 || entry.key > 127 || !Utils::valid_pointer(entry.value) || !seenAreas.emplace(entry.key).second)
            continue;

        HideoutZoneInfo zone{};
        zone.areaType = entry.key;
        zone.area = entry.value;
        if (areaBatchOk)
        {
            zone.data = areaReads[areaIndex].data;
            zone.levels = areaReads[areaIndex].levels;
        }
        else
        {
            (void)mem.TryRead(zone.area + sdk::HideoutArea::Data, zone.data, kReadMode);
            (void)mem.TryRead(zone.area + sdk::HideoutArea::Levels, zone.levels, kReadMode);
        }
        if (!Utils::valid_pointer(zone.data))
            continue;
        if (dataBatchOk)
        {
            zone.currentLevel = areaReads[areaIndex].currentLevel;
            zone.status = areaReads[areaIndex].status;
        }
        else
        {
            (void)mem.TryRead(zone.data + sdk::HideoutAreaData::CurrentLevel, zone.currentLevel, kReadMode);
            (void)mem.TryRead(zone.data + sdk::HideoutAreaData::Status, zone.status, kReadMode);
        }
        zone.maxLevel = zone.status == 9;
        if (zone.maxLevel)
            ++result.maxLevelZones;
        if (IsReadyStatus(zone.status))
            ++result.readyZones;

        std::int32_t levelCount = 0;
        if (!zone.maxLevel && Utils::valid_pointer(zone.levels) && mem.TryRead(zone.levels + 0x18, levelCount, kReadMode) &&
            levelCount > 0 && levelCount <= kMaxLevels && zone.currentLevel >= 0 && zone.currentLevel + 1 < levelCount)
        {
            const std::uint64_t nextAddress = zone.levels + 0x20 + static_cast<std::uint64_t>(zone.currentLevel + 1) * sizeof(std::uint64_t);
            (void)mem.TryRead(nextAddress, zone.nextLevel, kReadMode);
            if (Utils::valid_pointer(zone.nextLevel))
                (void)mem.TryRead(zone.nextLevel + sdk::HideoutAreaLevel::Stage, zone.stage, kReadMode);
            zone.nextStageValid = Utils::valid_pointer(zone.stage);
        }

        if (zone.nextStageValid)
        {
            std::uint64_t relatedRequirements = 0;
            std::uint64_t requirementList = 0;
            std::uint64_t requirementArray = 0;
            std::int32_t requirementCount = 0;
            (void)mem.TryRead(zone.stage + sdk::HideoutStage::Requirements, relatedRequirements, kReadMode);
            if (Utils::valid_pointer(relatedRequirements))
                (void)mem.TryRead(relatedRequirements + sdk::HideoutRelatedRequirements::Data, requirementList, kReadMode);
            if (Utils::valid_pointer(requirementList))
            {
                (void)mem.TryRead(requirementList + 0x10, requirementArray, kReadMode);
                (void)mem.TryRead(requirementList + 0x18, requirementCount, kReadMode);
            }

            if (Utils::valid_pointer(requirementArray) && requirementCount >= 0 && requirementCount <= kMaxRequirements)
            {
                std::vector<std::uint64_t> requirementPointers(static_cast<std::size_t>(requirementCount));
                if (requirementCount == 0 || mem.Read(requirementArray + 0x20, requirementPointers.data(), requirementPointers.size() * sizeof(std::uint64_t),
                                                      kReadMode, "Hideout requirements"))
                {
                    for (const std::uint64_t requirementAddress : requirementPointers)
                    {
                        if (!Utils::valid_pointer(requirementAddress) || !CanRead(request, context))
                            continue;
                        HideoutRequirementInfo requirement{};
                        requirement.address = requirementAddress;
                        requirement.runtimeClass = ReadBehaviourClassName(requirementAddress);
                        requirement.kind = ClassifyRequirement(requirement.runtimeClass);
                        (void)mem.TryRead(requirementAddress + sdk::HideoutRequirement::Fulfilled, requirement.fulfilled, kReadMode);

                        if (requirement.kind == HideoutRequirementKind::Item || requirement.kind == HideoutRequirementKind::Tool)
                        {
                            requirement.itemTemplateId = ReadManagedString(requirementAddress + sdk::HideoutItemRequirement::TemplateId);
                            (void)mem.TryRead(requirementAddress + sdk::HideoutItemRequirement::UserItemsCount, requirement.currentCount, kReadMode);
                            (void)mem.TryRead(requirementAddress + sdk::HideoutItemRequirement::RequiredCount, requirement.requiredCount, kReadMode);
                            requirement.currentCount = (std::max)(0, requirement.currentCount);
                            requirement.requiredCount = (std::max)(0, requirement.requiredCount);
                            requirement.itemName = BSGidToName(requirement.itemTemplateId);
                            if (requirement.itemName.empty() || requirement.itemName == "NoData" || requirement.itemName == "ERR")
                                requirement.itemName = requirement.itemTemplateId.empty() ? "Unknown item" : requirement.itemTemplateId;
                        }
                        else if (requirement.kind == HideoutRequirementKind::Area)
                        {
                            (void)mem.TryRead(requirementAddress + sdk::HideoutAreaRequirement::AreaType, requirement.requiredArea, kReadMode);
                            (void)mem.TryRead(requirementAddress + sdk::HideoutAreaRequirement::RequiredLevel, requirement.requiredLevel, kReadMode);
                        }
                        else if (requirement.kind == HideoutRequirementKind::Skill)
                        {
                            requirement.skillName = ReadManagedString(requirementAddress + sdk::HideoutSkillRequirement::SkillName);
                            (void)mem.TryRead(requirementAddress + sdk::HideoutSkillRequirement::SkillLevel, requirement.skillLevel, kReadMode);
                        }
                        else if (requirement.kind == HideoutRequirementKind::TraderLoyalty)
                        {
                            requirement.traderId = ReadManagedString(requirementAddress + sdk::HideoutTraderLoyaltyRequirement::TraderId);
                            (void)mem.TryRead(requirementAddress + sdk::HideoutTraderLoyaltyRequirement::LoyaltyLevel, requirement.loyaltyLevel, kReadMode);
                        }
                        else if (requirement.kind == HideoutRequirementKind::TraderUnlock)
                        {
                            requirement.traderId = ReadManagedString(requirementAddress + sdk::HideoutTraderUnlockRequirement::TraderId);
                        }

                        ++result.totalRequirements;
                        if (requirement.fulfilled)
                            ++result.fulfilledRequirements;
                        zone.requirements.push_back(std::move(requirement));
                    }
                }
            }
        }

        result.zones.push_back(std::move(zone));
    }

    std::sort(result.zones.begin(), result.zones.end(), [](const HideoutZoneInfo& left, const HideoutZoneInfo& right) { return left.areaType < right.areaType; });

    std::map<std::string, HideoutNeededItem> neededById;
    for (const HideoutZoneInfo& zone : result.zones)
    {
        for (const HideoutRequirementInfo& requirement : zone.requirements)
        {
            if ((requirement.kind != HideoutRequirementKind::Item && requirement.kind != HideoutRequirementKind::Tool) || requirement.itemTemplateId.empty())
                continue;
            const std::int32_t stillNeeded = (std::max)(0, requirement.requiredCount - requirement.currentCount);
            if (stillNeeded <= 0)
                continue;
            HideoutNeededItem& item = neededById[requirement.itemTemplateId];
            item.itemTemplateId = requirement.itemTemplateId;
            item.itemName = requirement.itemName;
            item.currentCount = (std::max)(item.currentCount, requirement.currentCount);
            item.requiredCount = (std::max)(item.requiredCount, requirement.requiredCount);
            item.stillNeeded = (std::max)(item.stillNeeded, stillNeeded);
            const std::string zoneName = HideoutAreaName(zone.areaType);
            if (std::find(item.zones.begin(), item.zones.end(), zoneName) == item.zones.end())
                item.zones.push_back(zoneName);
        }
    }

    for (auto& [id, item] : neededById)
    {
        item.marketPrice = (std::max)(0, Marketprice(id));
        result.missingItemCount += item.stillNeeded;
        result.estimatedMissingValue += static_cast<std::int64_t>(item.stillNeeded) * item.marketPrice;
        result.neededItems.push_back(std::move(item));
    }
    std::sort(result.neededItems.begin(), result.neededItems.end(), [](const HideoutNeededItem& left, const HideoutNeededItem& right)
    {
        const std::int64_t leftValue = static_cast<std::int64_t>(left.stillNeeded) * left.marketPrice;
        const std::int64_t rightValue = static_cast<std::int64_t>(right.stillNeeded) * right.marketPrice;
        if (leftValue != rightValue)
            return leftValue > rightValue;
        return left.itemName < right.itemName;
    });

    result.scanMilliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    result.state = result.zones.empty() ? HideoutScanState::Failed : HideoutScanState::Complete;
    result.message = result.zones.empty() ? "HideoutController was found, but no valid zones were read." : "Hideout scan complete.";
    Publish(std::move(result), request);
}

