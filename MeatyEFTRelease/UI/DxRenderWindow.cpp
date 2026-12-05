#include "debug.h"
#include "DxRenderWindow.h"
#include "fuserRender.h"
#include "IconsFontAwesome7.h"
#include "../resource.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <dwmapi.h>
#include <dwrite_3.h>
#include <eh.h>
#include <filesystem>
#include <mmsystem.h>
#include <sstream>
#include <utility>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "winmm.lib")

using Microsoft::WRL::ComPtr;

DxRenderWindow g_DxWindow;

namespace
{
    constexpr const wchar_t* DX_RENDER_WINDOW_CLASS_NAME = L"DxRenderWindowClass";
    constexpr std::size_t MAX_TEXT_FORMAT_CACHE = 128;
    constexpr std::size_t MAX_TEXT_LAYOUT_CACHE = 2048;
    constexpr std::size_t MAX_RETAINED_DRAW_COMMAND_CAPACITY = 32768;

    constexpr float MAX_DRAW_COORD = 250000.0f;
    constexpr float MAX_DRAW_SIZE = 100000.0f;
    constexpr float MAX_DRAW_THICKNESS = 500.0f;
    constexpr float MAX_FONT_SIZE = 256.0f;
    constexpr std::size_t MAX_DRAW_TEXT_BYTES = 2048;
    constexpr const wchar_t* FONT_AWESOME_FAMILY = L"Font Awesome 7 Free";

    std::atomic_uint64_t g_droppedDrawCommands{ 0 };

    bool IsSafeCoord(float value) noexcept
    {
        return std::isfinite(value) && std::fabs(value) <= MAX_DRAW_COORD;
    }

    bool IsSafePositiveSize(float value) noexcept
    {
        return std::isfinite(value) && value > 0.0f && value <= MAX_DRAW_SIZE;
    }

    bool IsSafeThickness(float value) noexcept
    {
        return std::isfinite(value) && value > 0.0f && value <= MAX_DRAW_THICKNESS;
    }

    bool IsSafeFontSize(float value) noexcept
    {
        return value == 0.0f || (std::isfinite(value) && value > 0.0f && value <= MAX_FONT_SIZE);
    }

    bool IsSafeScale(float value) noexcept
    {
        return std::isfinite(value) && value > 0.0f && value <= 100.0f;
    }

    float Clamp01Safe(float value, float fallback = 0.0f) noexcept
    {
        if (!std::isfinite(value))
            return fallback;

        return std::clamp(value, 0.0f, 1.0f);
    }

    bool IsSafeText(const std::string& text) noexcept
    {
        return !text.empty() && text.size() <= MAX_DRAW_TEXT_BYTES;
    }

    class FuserSehException : public std::exception
    {
    public:
        FuserSehException(unsigned int code, EXCEPTION_POINTERS* exceptionPointers)
            : m_code(code)
        {
            void* address = nullptr;

            if (exceptionPointers && exceptionPointers->ExceptionRecord)
                address = exceptionPointers->ExceptionRecord->ExceptionAddress;

            std::ostringstream ss;
            ss << "SEH exception. Code: 0x" << std::hex << m_code << " Address: " << address;
            m_message = ss.str();
        }

        const char* what() const noexcept override
        {
            return m_message.c_str();
        }

    private:
        unsigned int m_code = 0;
        std::string m_message;
    };

    void FuserSehTranslator(unsigned int code, EXCEPTION_POINTERS* exceptionPointers)
    {
        throw FuserSehException(code, exceptionPointers);
    }

    void LogFuserCrash(const std::string& message)
    {
        LOGS.logError("[FUSER][CRASH] " + message);
    }

    void LogFuserRenderer(const std::string& message)
    {
        LOGS.logError("[FUSER][DX11] " + message);
    }

    class ScopedTimerResolution
    {
    public:
        ScopedTimerResolution()
        {
            m_active = (timeBeginPeriod(1) == TIMERR_NOERROR);
        }

        ~ScopedTimerResolution()
        {
            if (m_active)
                timeEndPeriod(1);
        }

        ScopedTimerResolution(const ScopedTimerResolution&) = delete;
        ScopedTimerResolution& operator=(const ScopedTimerResolution&) = delete;

    private:
        bool m_active = false;
    };

    class ScopedPerMonitorDpiAwareness
    {
    public:
        ScopedPerMonitorDpiAwareness()
        {
            const HMODULE user32 = GetModuleHandleW(L"user32.dll");
            if (!user32)
                return;

            m_setContext = reinterpret_cast<SetContextFn>(
                GetProcAddress(user32, "SetThreadDpiAwarenessContext"));

            if (m_setContext)
            {
                m_previousContext = m_setContext(
                    DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            }
        }

        ~ScopedPerMonitorDpiAwareness()
        {
            if (m_setContext && m_previousContext)
                m_setContext(m_previousContext);
        }

    private:
        using SetContextFn = DPI_AWARENESS_CONTEXT(WINAPI*)(
            DPI_AWARENESS_CONTEXT);

        SetContextFn m_setContext = nullptr;
        DPI_AWARENESS_CONTEXT m_previousContext = nullptr;
    };
}

bool DxRenderWindow::IsDrawCommandSafe(const DxRenderWindow::DrawCommand& cmd) noexcept
{
    switch (cmd.type)
    {
    case DrawCommandType::Line:
        return IsSafeCoord(cmd.x) &&
            IsSafeCoord(cmd.y) &&
            IsSafeCoord(cmd.x2) &&
            IsSafeCoord(cmd.y2) &&
            IsSafeThickness(cmd.thickness);

    case DrawCommandType::Rect:
    case DrawCommandType::ScreenRect:
    case DrawCommandType::FilledRect:
        return IsSafeCoord(cmd.x) &&
            IsSafeCoord(cmd.y) &&
            IsSafePositiveSize(cmd.w) &&
            IsSafePositiveSize(cmd.h);

    case DrawCommandType::Box:
        return IsSafeCoord(cmd.x) &&
            IsSafeCoord(cmd.y) &&
            IsSafePositiveSize(cmd.w) &&
            IsSafePositiveSize(cmd.h) &&
            IsSafeThickness(cmd.thickness);

    case DrawCommandType::Circle:
        return IsSafeCoord(cmd.x) &&
            IsSafeCoord(cmd.y) &&
            IsSafePositiveSize(cmd.radius) &&
            IsSafeThickness(cmd.thickness);

    case DrawCommandType::FilledCircle:
        return IsSafeCoord(cmd.x) &&
            IsSafeCoord(cmd.y) &&
            IsSafePositiveSize(cmd.radius);

    case DrawCommandType::Silhouette:
        return (!cmd.silhouetteSegments.empty() || !cmd.silhouettePolygons.empty()) &&
            cmd.silhouetteSegments.size() + cmd.silhouettePolygons.size() <= 128 &&
            std::all_of(cmd.silhouettePolygons.begin(), cmd.silhouettePolygons.end(), [](const auto& polygon)
                {
                    return polygon.size() >= 3 && polygon.size() <= 64 &&
                        std::all_of(polygon.begin(), polygon.end(), [](const glm::vec2& p)
                            { return IsSafeCoord(p.x) && IsSafeCoord(p.y); });
                }) &&
            IsSafeThickness(cmd.thickness) &&
            std::all_of(cmd.silhouetteSegments.begin(), cmd.silhouetteSegments.end(), [](const DxSilhouetteSegment& segment)
                {
                    return IsSafeCoord(segment.start.x) && IsSafeCoord(segment.start.y) &&
                        IsSafeCoord(segment.end.x) && IsSafeCoord(segment.end.y) &&
                        IsSafePositiveSize(segment.startRadius) && IsSafePositiveSize(segment.endRadius);
                });

    case DrawCommandType::Text:
        return IsSafeCoord(cmd.x) &&
            IsSafeCoord(cmd.y) &&
            IsSafeText(cmd.text) &&
            IsSafeFontSize(cmd.fontSize);

    case DrawCommandType::MarkerWithText:
        return IsSafeCoord(cmd.x) &&
            IsSafeCoord(cmd.y) &&
            IsSafePositiveSize(cmd.markerSize) &&
            IsSafeFontSize(cmd.fontSize) &&
            IsSafeThickness(cmd.thickness) &&
            (cmd.text.empty() || IsSafeText(cmd.text));

    default:
        return false;
    }
}

DxRenderWindow::DxRenderWindow()
    : m_configSnapshot(std::make_shared<const DxWindowConfig>())
{
}

DxRenderWindow::~DxRenderWindow()
{
    Shutdown();
}

bool DxRenderWindow::Init(const DxWindowConfig& config)
{
    Shutdown();

    m_configSnapshot.store(
        std::make_shared<const DxWindowConfig>(config),
        std::memory_order_release);

    RefreshMonitorList();
    m_initialized.store(true, std::memory_order_release);

    if (config.autoStart)
        return Start();

    return true;
}

bool DxRenderWindow::Start()
{
    if (!m_initialized.load(std::memory_order_acquire))
        return false;

    if (m_running.load(std::memory_order_acquire))
        return true;

    if (m_renderThread.joinable())
        m_renderThread.join();

    m_stopRequested.store(false, std::memory_order_release);
    m_windowReady.store(false, std::memory_order_release);
    m_running.store(true, std::memory_order_release);

    try
    {
        m_renderThread = std::thread(&DxRenderWindow::RenderLoop, this);
    }
    catch (...)
    {
        m_running.store(false, std::memory_order_release);
        m_windowReady.store(false, std::memory_order_release);
        return false;
    }

    return true;
}

void DxRenderWindow::Stop()
{
    m_stopRequested.store(true, std::memory_order_release);

    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (hwnd)
    {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    else
    {
        DWORD threadId = m_renderThreadId.load(std::memory_order_acquire);
        if (threadId != 0)
            PostThreadMessageW(threadId, WM_QUIT, 0, 0);
    }

    if (m_renderThread.joinable() && m_renderThread.get_id() != std::this_thread::get_id())
        m_renderThread.join();

    m_running.store(false, std::memory_order_release);
    m_windowReady.store(false, std::memory_order_release);
    m_renderThreadId.store(0, std::memory_order_release);
}

void DxRenderWindow::Shutdown()
{
    Stop();

    ReleaseDrawStorageUnlocked();
    m_initialized.store(false, std::memory_order_release);
}

bool DxRenderWindow::IsInitialized() const
{
    return m_initialized.load(std::memory_order_acquire);
}

bool DxRenderWindow::IsRunning() const
{
    return m_running.load(std::memory_order_acquire);
}

bool DxRenderWindow::IsWindowReady() const
{
    return m_windowReady.load(std::memory_order_acquire);
}

HWND DxRenderWindow::GetHWND() const
{
    return m_hwnd.load(std::memory_order_acquire);
}

int DxRenderWindow::GetWindowWidth() const
{
    return m_windowWidth.load(std::memory_order_acquire);
}

int DxRenderWindow::GetWindowHeight() const
{
    return m_windowHeight.load(std::memory_order_acquire);
}

DxFuserPerformanceSnapshot
DxRenderWindow::GetPerformanceSnapshot() const noexcept
{
    DxFuserPerformanceSnapshot snapshot{};

    snapshot.frameInterval = {
        m_frameIntervalLastMs.load(std::memory_order_relaxed),
        m_frameIntervalAverageMs.load(std::memory_order_relaxed),
        m_frameIntervalPeakMs.load(std::memory_order_relaxed)
    };
    snapshot.build = {
        m_buildLastMs.load(std::memory_order_relaxed),
        m_buildAverageMs.load(std::memory_order_relaxed),
        m_buildPeakMs.load(std::memory_order_relaxed)
    };
    snapshot.draw = {
        m_drawLastMs.load(std::memory_order_relaxed),
        m_drawAverageMs.load(std::memory_order_relaxed),
        m_drawPeakMs.load(std::memory_order_relaxed)
    };
    snapshot.present = {
        m_presentLastMs.load(std::memory_order_relaxed),
        m_presentAverageMs.load(std::memory_order_relaxed),
        m_presentPeakMs.load(std::memory_order_relaxed)
    };
    snapshot.presentedFPS = snapshot.frameInterval.averageMs > 0.0
        ? 1000.0 / snapshot.frameInterval.averageMs
        : 0.0;
    snapshot.commandCount =
        m_lastCommandCount.load(std::memory_order_relaxed);
    snapshot.frameCount =
        m_renderedFrameCount.load(std::memory_order_relaxed);
    snapshot.droppedCommandCount =
        g_droppedDrawCommands.load(std::memory_order_relaxed);

    return snapshot;
}

void DxRenderWindow::ResetPerformanceStatistics() noexcept
{
    m_frameIntervalLastMs.store(0.0, std::memory_order_relaxed);
    m_frameIntervalAverageMs.store(0.0, std::memory_order_relaxed);
    m_frameIntervalPeakMs.store(0.0, std::memory_order_relaxed);
    m_buildLastMs.store(0.0, std::memory_order_relaxed);
    m_buildAverageMs.store(0.0, std::memory_order_relaxed);
    m_buildPeakMs.store(0.0, std::memory_order_relaxed);
    m_drawLastMs.store(0.0, std::memory_order_relaxed);
    m_drawAverageMs.store(0.0, std::memory_order_relaxed);
    m_drawPeakMs.store(0.0, std::memory_order_relaxed);
    m_presentLastMs.store(0.0, std::memory_order_relaxed);
    m_presentAverageMs.store(0.0, std::memory_order_relaxed);
    m_presentPeakMs.store(0.0, std::memory_order_relaxed);
    m_lastCommandCount.store(0, std::memory_order_relaxed);
    m_renderedFrameCount.store(0, std::memory_order_relaxed);
    g_droppedDrawCommands.store(0, std::memory_order_relaxed);
}

void DxRenderWindow::RecordTiming(
    double durationMs,
    std::atomic<double>& last,
    std::atomic<double>& average,
    std::atomic<double>& peak) noexcept
{
    last.store(durationMs, std::memory_order_relaxed);

    const double currentAverage = average.load(std::memory_order_relaxed);
    average.store(
        currentAverage <= 0.0
        ? durationMs
        : (currentAverage * 0.90) + (durationMs * 0.10),
        std::memory_order_relaxed);

    double currentPeak = peak.load(std::memory_order_relaxed);
    while (durationMs > currentPeak &&
        !peak.compare_exchange_weak(
            currentPeak,
            durationMs,
            std::memory_order_relaxed,
            std::memory_order_relaxed))
    {
    }
}

DxWindowConfig DxRenderWindow::GetConfig() const
{
    return GetConfigSnapshot();
}

void DxRenderWindow::SetConfig(const DxWindowConfig& config)
{
    m_configSnapshot.store(
        std::make_shared<const DxWindowConfig>(config),
        std::memory_order_release);
}

bool DxRenderWindow::RefreshMonitorList()
{
    std::vector<DxMonitorInfo> monitors;
    EnumDisplayMonitors(nullptr, nullptr, DxRenderWindow::MonitorEnumProc, reinterpret_cast<LPARAM>(&monitors));

    if (monitors.empty())
    {
        DxMonitorInfo fallback{};
        fallback.index = 0;
        fallback.name = L"Primary Monitor";
        fallback.deviceName = L"DISPLAY";
        fallback.x = 0;
        fallback.y = 0;
        fallback.width = GetSystemMetrics(SM_CXSCREEN);
        fallback.height = GetSystemMetrics(SM_CYSCREEN);
        fallback.refreshRate = 60;
        fallback.primary = true;
        monitors.push_back(std::move(fallback));
    }

    {
        std::lock_guard<std::mutex> lock(m_monitorMutex);
        m_monitors = std::move(monitors);
    }

    return true;
}

std::vector<DxMonitorInfo> DxRenderWindow::GetMonitors() const
{
    std::lock_guard<std::mutex> lock(m_monitorMutex);
    return m_monitors;
}

DxMonitorInfo DxRenderWindow::GetCurrentMonitor() const
{
    DxWindowConfig cfg = GetConfigSnapshot();

    std::lock_guard<std::mutex> lock(m_monitorMutex);
    if (m_monitors.empty())
        return DxMonitorInfo{};

    const int index = std::clamp(cfg.monitorIndex, 0, static_cast<int>(m_monitors.size()) - 1);
    return m_monitors[index];
}

bool DxRenderWindow::SetMonitor(int monitorIndex)
{
    {
        std::lock_guard<std::mutex> lock(m_monitorMutex);
        if (monitorIndex < 0 || monitorIndex >= static_cast<int>(m_monitors.size()))
            return false;
    }

    DxWindowConfig config = GetConfigSnapshot();
    config.monitorIndex = monitorIndex;
    SetConfig(config);

    return true;
}

float DxRenderWindow::GetFinalRenderScale() const
{
    return GetFinalScale(GetConfigSnapshot());
}

void DxRenderWindow::BeginDrawList()
{
    m_pendingDrawList.clear();
}

void DxRenderWindow::SubmitDrawList()
{
    if (m_renderDrawList.capacity() > MAX_RETAINED_DRAW_COMMAND_CAPACITY &&
        m_pendingDrawList.size() < MAX_RETAINED_DRAW_COMMAND_CAPACITY / 2)
    {
        std::vector<DrawCommand>().swap(m_renderDrawList);
    }

    m_renderDrawList.swap(m_pendingDrawList);
    m_pendingDrawList.clear();
    m_lastCommandCount.store(
        m_renderDrawList.size(),
        std::memory_order_relaxed);
}

void DxRenderWindow::ClearDrawLists()
{
    ReleaseDrawStorageUnlocked();
}

void DxRenderWindow::DrawLine(float x1, float y1, float x2, float y2, const glm::vec4& colour, float thickness)
{
    DrawCommand cmd{};
    cmd.type = DrawCommandType::Line;
    cmd.x = x1;
    cmd.y = y1;
    cmd.x2 = x2;
    cmd.y2 = y2;
    cmd.colour = colour;
    cmd.thickness = thickness;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawRect(float x, float y, float w, float h, const glm::vec4& colour, float thickness)
{
    DrawCommand cmd{};
    cmd.type = DrawCommandType::Rect;
    cmd.x = x;
    cmd.y = y;
    cmd.w = w;
    cmd.h = h;
    cmd.colour = colour;
    cmd.thickness = thickness;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawScreenRect(float x, float y, float w, float h, const glm::vec4& colour, float thickness)
{
    DrawCommand cmd{};
    cmd.type = DrawCommandType::ScreenRect;
    cmd.x = x;
    cmd.y = y;
    cmd.w = w;
    cmd.h = h;
    cmd.colour = colour;
    cmd.thickness = thickness;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawFilledRect(float x, float y, float w, float h, const glm::vec4& colour)
{
    DrawCommand cmd{};
    cmd.type = DrawCommandType::FilledRect;
    cmd.x = x;
    cmd.y = y;
    cmd.w = w;
    cmd.h = h;
    cmd.colour = colour;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawBox(
    float x,
    float y,
    float w,
    float h,
    const glm::vec4& outlineColour,
    float outlineThickness,
    const glm::vec4& fillColour,
    bool filled)
{
    DrawCommand cmd{};
    cmd.type = DrawCommandType::Box;
    cmd.x = x;
    cmd.y = y;
    cmd.w = w;
    cmd.h = h;
    cmd.outlineColour = outlineColour;
    cmd.fillColour = fillColour;
    cmd.thickness = outlineThickness;
    cmd.filled = filled;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawCircle(float x, float y, float radius, const glm::vec4& colour, float thickness)
{
    DrawCommand cmd{};
    cmd.type = DrawCommandType::Circle;
    cmd.x = x;
    cmd.y = y;
    cmd.radius = radius;
    cmd.colour = colour;
    cmd.thickness = thickness;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawFilledCircle(float x, float y, float radius, const glm::vec4& colour)
{
    DrawCommand cmd{};
    cmd.type = DrawCommandType::FilledCircle;
    cmd.x = x;
    cmd.y = y;
    cmd.radius = radius;
    cmd.colour = colour;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawSilhouettePolygons(const std::vector<std::vector<glm::vec2>>& polygons, const glm::vec4& fillColour, const glm::vec4& outlineColour, float outlineThickness)
{
    if (polygons.empty()) return;
    DrawCommand cmd{};
    cmd.type = DrawCommandType::Silhouette;
    cmd.silhouettePolygons = polygons;
    cmd.fillColour = fillColour;
    cmd.outlineColour = outlineColour;
    cmd.thickness = outlineThickness;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawSilhouette(const std::vector<DxSilhouetteSegment>& segments, const glm::vec4& fillColour, const glm::vec4& outlineColour, float outlineThickness)
{
    if (segments.empty())
        return;

    DrawCommand cmd{};
    cmd.type = DrawCommandType::Silhouette;
    cmd.silhouetteSegments = segments;
    cmd.fillColour = fillColour;
    cmd.outlineColour = outlineColour;
    cmd.thickness = outlineThickness;
    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawString(
    const std::string& text,
    float x,
    float y,
    const glm::vec4& colour,
    bool centered,
    bool outlined,
    const glm::vec4& outlineColour)
{
    DrawString(text, x, y, 0.0f, colour, centered, outlined, outlineColour, L"");
}

void DxRenderWindow::DrawString(
    const std::string& text,
    float x,
    float y,
    float size,
    const glm::vec4& colour,
    bool centered,
    bool outlined,
    const glm::vec4& outlineColour,
    const std::wstring& fontName,
    bool shadowed,
    float shadowOffset)
{
    if (text.empty())
        return;

    DrawCommand cmd{};
    cmd.type = DrawCommandType::Text;
    cmd.text = text;
    cmd.x = x;
    cmd.y = y;
    cmd.fontSize = size;
    cmd.fontName = fontName;
    cmd.textColour = colour;
    cmd.outlineColour = outlineColour;
    cmd.outlineColour.a = std::clamp(outlineColour.a * colour.a, 0.0f, 1.0f);
    cmd.centered = centered;
    cmd.outlined = outlined;
    cmd.shadowed = shadowed;
    cmd.shadowOffset = shadowOffset;

    PushDrawCommand(std::move(cmd));
}

void DxRenderWindow::DrawMarkerWithText(
    float x,
    float y,
    float markerSize,
    const std::string& text,
    const glm::vec4& markerOutlineColour,
    const glm::vec4& markerFillColour,
    const glm::vec4& textColour,
    float textSize,
    float textOffsetY,
    float outlineThickness,
    bool outlinedText,
    const glm::vec4& textOutlineColour,
    MarkerShape shape,
    bool textShadow,
    float shadowOffset)
{
    DrawCommand cmd{};
    cmd.type = DrawCommandType::MarkerWithText;
    cmd.x = x;
    cmd.y = y;
    cmd.markerSize = markerSize;
    cmd.text = text;
    cmd.fontSize = textSize;
    cmd.textOffsetY = textOffsetY;
    cmd.outlineColour = markerOutlineColour;
    cmd.fillColour = markerFillColour;
    cmd.textColour = textColour;
    cmd.thickness = outlineThickness;
    cmd.outlined = outlinedText;
    cmd.shadowed = textShadow;
    cmd.shadowOffset = shadowOffset;
    cmd.markerShape = shape;
    cmd.colour = textOutlineColour;
    cmd.colour.a = std::clamp(textOutlineColour.a * textColour.a, 0.0f, 1.0f);
    PushDrawCommand(std::move(cmd));
}

bool DxRenderWindow::CreateAppWindow()
{
    RefreshMonitorList();

    const DxWindowConfig cfg = GetConfigSnapshot();
    const DxMonitorInfo monitor = GetCurrentMonitor();

    m_selectedRefreshRate.store(std::max(1, monitor.refreshRate), std::memory_order_release);

    int width = cfg.windowWidth;
    int height = cfg.windowHeight;

    if (cfg.fullscreen || cfg.useMonitorSize)
    {
        width = monitor.width;
        height = monitor.height;
    }

    width = std::max(1, width);
    height = std::max(1, height);

    int x = monitor.x;
    int y = monitor.y;

    if (!cfg.fullscreen && !cfg.useMonitorSize)
    {
        x = monitor.x + ((monitor.width - width) / 2);
        y = monitor.y + ((monitor.height - height) / 2);
    }

    HINSTANCE hInstance = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = DxRenderWindow::WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR | LR_SHARED));
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = DX_RENDER_WINDOW_CLASS_NAME;

    const ATOM atom = RegisterClassExW(&wc);
    if (!atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;

    const bool borderless = cfg.fullscreen || cfg.borderless;
    const DWORD style = borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW;

    DWORD exStyle = 0;
    exStyle |= cfg.topMost ? WS_EX_TOPMOST : 0;
    exStyle |= cfg.showInTaskbar ? WS_EX_APPWINDOW : WS_EX_TOOLWINDOW;

    if (cfg.transparentBackground)
        exStyle |= WS_EX_LAYERED;

    RECT windowRect{};
    windowRect.left = x;
    windowRect.top = y;
    windowRect.right = x + width;
    windowRect.bottom = y + height;

    if (!borderless)
        AdjustWindowRectEx(&windowRect, style, FALSE, exStyle);

    HWND hwnd = CreateWindowExW(
        exStyle,
        DX_RENDER_WINDOW_CLASS_NAME,
        L"DxRenderWindow",
        style,
        windowRect.left,
        windowRect.top,
        windowRect.right - windowRect.left,
        windowRect.bottom - windowRect.top,
        nullptr,
        nullptr,
        hInstance,
        this
    );

    if (!hwnd)
        return false;

    m_hwnd.store(hwnd, std::memory_order_release);
    m_windowWidth.store(width, std::memory_order_release);
    m_windowHeight.store(height, std::memory_order_release);
    m_dpiScale.store(GetDpiScaleForWindow(hwnd), std::memory_order_release);

    if (cfg.transparentBackground)
    {
        SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);

        MARGINS margins{};
        margins.cxLeftWidth = -1;
        margins.cxRightWidth = -1;
        margins.cyTopHeight = -1;
        margins.cyBottomHeight = -1;
        DwmExtendFrameIntoClientArea(hwnd, &margins);
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    return true;
}

bool DxRenderWindow::CreateDeviceResources()
{
    UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;

    const D3D_FEATURE_LEVEL featureLevels[] =
    {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    D3D_FEATURE_LEVEL createdFeatureLevel{};

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        createFlags,
        featureLevels,
        ARRAYSIZE(featureLevels),
        D3D11_SDK_VERSION,
        m_d3dDevice.GetAddressOf(),
        &createdFeatureLevel,
        m_d3dContext.GetAddressOf()
    );

    if (FAILED(hr))
        return false;

    ComPtr<IDXGIDevice> dxgiDevice;
    hr = m_d3dDevice.As(&dxgiDevice);
    if (FAILED(hr))
        return false;

    // Avoid the default multi-frame render-ahead queue.  On a fuser this is
    // visible as input/motion latency even while the FPS counter stays high.
    ComPtr<IDXGIDevice1> dxgiDevice1;
    if (SUCCEEDED(dxgiDevice.As(&dxgiDevice1)))
        dxgiDevice1->SetMaximumFrameLatency(1);

    ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(adapter.GetAddressOf());
    if (FAILED(hr))
        return false;

    hr = adapter->GetParent(IID_PPV_ARGS(m_dxgiFactory.GetAddressOf()));
    if (FAILED(hr))
        return false;

    HWND hwnd = m_hwnd.load(std::memory_order_acquire);
    if (!hwnd)
        return false;

    DXGI_SWAP_CHAIN_DESC swapDesc{};
    swapDesc.BufferCount = 2;
    swapDesc.BufferDesc.Width = static_cast<UINT>(std::max(1, m_windowWidth.load(std::memory_order_acquire)));
    swapDesc.BufferDesc.Height = static_cast<UINT>(std::max(1, m_windowHeight.load(std::memory_order_acquire)));
    swapDesc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swapDesc.BufferDesc.RefreshRate.Numerator = static_cast<UINT>(std::max(1, m_selectedRefreshRate.load(std::memory_order_acquire)));
    swapDesc.BufferDesc.RefreshRate.Denominator = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.OutputWindow = hwnd;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.SampleDesc.Quality = 0;
    swapDesc.Windowed = TRUE;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    hr = m_dxgiFactory->CreateSwapChain(m_d3dDevice.Get(), &swapDesc, m_swapChain.GetAddressOf());
    if (FAILED(hr))
        return false;

    m_dxgiFactory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2dFactory.GetAddressOf());
    if (FAILED(hr))
        return false;

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf())
    );

    if (FAILED(hr))
        return false;

    ComPtr<IDWriteFactory5> dwriteFactory5;
    ComPtr<IDWriteFontFile> fontAwesomeFile;
    ComPtr<IDWriteFontSetBuilder1> fontAwesomeSetBuilder;
    ComPtr<IDWriteFontSet> fontAwesomeSet;
    ComPtr<IDWriteFontCollection1> fontAwesomeCollection;
    const std::filesystem::path fontAwesomePath = std::filesystem::absolute(std::filesystem::path(L"fonts") / L"fa-solid-900.otf");
    if (SUCCEEDED(m_dwriteFactory.As(&dwriteFactory5)) &&
        SUCCEEDED(m_dwriteFactory->CreateFontFileReference(fontAwesomePath.c_str(), nullptr, fontAwesomeFile.GetAddressOf())) &&
        SUCCEEDED(dwriteFactory5->CreateFontSetBuilder(fontAwesomeSetBuilder.GetAddressOf())) &&
        SUCCEEDED(fontAwesomeSetBuilder->AddFontFile(fontAwesomeFile.Get())) &&
        SUCCEEDED(fontAwesomeSetBuilder->CreateFontSet(fontAwesomeSet.GetAddressOf())) &&
        SUCCEEDED(dwriteFactory5->CreateFontCollectionFromFontSet(fontAwesomeSet.Get(), fontAwesomeCollection.GetAddressOf())))
    {
        fontAwesomeCollection.As(&m_fontAwesomeCollection);
    }

    return CreateRenderTargets();
}

bool DxRenderWindow::CreateRenderTargets()
{
    if (!m_swapChain || !m_d3dDevice || !m_d2dFactory)
        return false;

    CleanupRenderTargets();

    ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf()));
    if (FAILED(hr))
        return false;

    hr = m_d3dDevice->CreateRenderTargetView(backBuffer.Get(), nullptr, m_renderTargetView.GetAddressOf());
    if (FAILED(hr))
        return false;

    ComPtr<IDXGISurface> dxgiSurface;
    hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(dxgiSurface.GetAddressOf()));
    if (FAILED(hr))
        return false;

    const DxWindowConfig cfg = GetConfigSnapshot();

    // Every fuser draw command is expressed in physical client pixels. Keeping
    // the Direct2D target at 96 DPI makes one D2D unit equal one back-buffer
    // pixel; monitor DPI is applied separately to optional size scaling only.
    constexpr float pixelDpi = 96.0f;

    const D2D1_ALPHA_MODE alphaMode = cfg.transparentBackground
        ? D2D1_ALPHA_MODE_PREMULTIPLIED
        : D2D1_ALPHA_MODE_IGNORE;

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_UNKNOWN, alphaMode),
        pixelDpi,
        pixelDpi
    );

    hr = m_d2dFactory->CreateDxgiSurfaceRenderTarget(dxgiSurface.Get(), &props, m_d2dRenderTarget.GetAddressOf());
    if (FAILED(hr))
        return false;

    if (cfg.antiAliasing)
    {
        m_d2dRenderTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        m_d2dRenderTarget->SetTextAntialiasMode(
            cfg.transparentBackground ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE
        );
    }
    else
    {
        m_d2dRenderTarget->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
        m_d2dRenderTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_ALIASED);
    }

    hr = m_d2dRenderTarget->CreateSolidColorBrush(
        D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
        m_solidBrush.GetAddressOf()
    );

    return SUCCEEDED(hr);
}

bool DxRenderWindow::RecreateRenderTargets()
{
    CleanupRenderTargets();
    return CreateRenderTargets();
}

bool DxRenderWindow::RecreateDeviceResources()
{
    CleanupDeviceResources();
    return CreateDeviceResources();
}

void DxRenderWindow::CleanupRenderTargets()
{
    if (m_d3dContext)
        m_d3dContext->OMSetRenderTargets(0, nullptr, nullptr);

    m_solidBrush.Reset();
    m_d2dRenderTarget.Reset();
    m_renderTargetView.Reset();
}

void DxRenderWindow::CleanupDeviceResources()
{
    if (m_d3dContext)
    {
        m_d3dContext->OMSetRenderTargets(0, nullptr, nullptr);
        m_d3dContext->ClearState();
        m_d3dContext->Flush();
    }

    CleanupRenderTargets();

    m_textFormatCache.clear();
    m_textLayoutCache.clear();
    m_textLayoutUseCounter = 0;
    m_fontAwesomeCollection.Reset();
    m_triangleMarkerGeometry.Reset();
    m_diamondMarkerGeometry.Reset();

    m_swapChain.Reset();
    m_dxgiFactory.Reset();
    m_d3dContext.Reset();
    m_d3dDevice.Reset();
    m_dwriteFactory.Reset();
    m_d2dFactory.Reset();
}

void DxRenderWindow::DestroyAppWindow()
{
    HWND hwnd = m_hwnd.exchange(nullptr, std::memory_order_acq_rel);
    if (hwnd && IsWindow(hwnd))
        DestroyWindow(hwnd);
}

void DxRenderWindow::RenderLoop()
{
    m_renderThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    m_frameLimiterPrimed = false;
    m_lastFrameLimitFPS = 0;

    // Monitor rectangles, client sizes and the Direct2D back buffer must all
    // use the same physical-pixel coordinate space.
    ScopedPerMonitorDpiAwareness dpiAwareness;
    ScopedTimerResolution timerResolution;
    _se_translator_function previousTranslator = _set_se_translator(FuserSehTranslator);

    constexpr DWORD kHighResolutionTimerFlag = 0x00000002;
    m_frameTimer = CreateWaitableTimerExW(
        nullptr,
        nullptr,
        kHighResolutionTimerFlag,
        TIMER_ALL_ACCESS);

    if (!m_frameTimer)
        m_frameTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

    auto cleanupAndExit = [&]()
        {
            if (m_frameTimer)
            {
                CancelWaitableTimer(m_frameTimer);
                CloseHandle(m_frameTimer);
                m_frameTimer = nullptr;
            }

            m_windowReady.store(false, std::memory_order_release);
            CleanupDeviceResources();
            DestroyAppWindow();
            m_running.store(false, std::memory_order_release);
            m_renderThreadId.store(0, std::memory_order_release);
            _set_se_translator(previousTranslator);
        };

    try
    {
        if (!CreateAppWindow())
        {
            LogFuserRenderer("CreateAppWindow failed.");
            cleanupAndExit();
            return;
        }

        if (!CreateDeviceResources())
        {
            LogFuserRenderer("CreateDeviceResources failed.");
            cleanupAndExit();
            return;
        }

        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        m_windowReady.store(true, std::memory_order_release);

        int consecutiveFailures = 0;
        auto previousFrameStart =
            std::chrono::steady_clock::time_point{};

        while (!m_stopRequested.load(std::memory_order_acquire))
        {
            const auto frameStart = std::chrono::steady_clock::now();

            if (previousFrameStart !=
                std::chrono::steady_clock::time_point{})
            {
                RecordTiming(
                    std::chrono::duration<double, std::milli>(
                        frameStart - previousFrameStart).count(),
                    m_frameIntervalLastMs,
                    m_frameIntervalAverageMs,
                    m_frameIntervalPeakMs);
            }

            previousFrameStart = frameStart;
            bool activeScene = false;

            try
            {
                ProcessMessages();
                if (m_stopRequested.load(std::memory_order_acquire))
                    break;

                const auto buildStart =
                    std::chrono::steady_clock::now();
                activeScene = BuildFrameDrawList();
                RecordTiming(
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() -
                        buildStart).count(),
                    m_buildLastMs,
                    m_buildAverageMs,
                    m_buildPeakMs);

                if (!RenderFrame())
                {
                    ++consecutiveFailures;
                    if (consecutiveFailures >= 10)
                    {
                        LogFuserCrash("Too many consecutive render failures. Stopping DX window.");
                        m_stopRequested.store(true, std::memory_order_release);
                    }
                }
                else
                {
                    consecutiveFailures = 0;
                    m_renderedFrameCount.fetch_add(
                        1,
                        std::memory_order_relaxed);
                }
            }
            catch (const FuserSehException& e)
            {
                ++consecutiveFailures;
                LogFuserCrash(std::string("Render thread SEH crash: ") + e.what() + " Stage: " + fuserRender::GetCurrentStage());
                ClearDrawLists();
            }
            catch (const std::exception& e)
            {
                ++consecutiveFailures;
                LogFuserCrash(std::string("Render thread std exception: ") + e.what() + " Stage: " + fuserRender::GetCurrentStage());
                ClearDrawLists();
            }
            catch (...)
            {
                ++consecutiveFailures;
                LogFuserCrash(std::string("Render thread unknown exception. Stage: ") + fuserRender::GetCurrentStage());
                ClearDrawLists();
            }

            if (consecutiveFailures >= 10)
            {
                LogFuserCrash("Too many consecutive render crashes. Stopping DX window.");
                m_stopRequested.store(true, std::memory_order_release);
                break;
            }

            LimitFrame(frameStart, activeScene);
        }
    }
    catch (...)
    {
        LogFuserCrash("Fatal exception escaped RenderLoop cleanup boundary.");
    }

    cleanupAndExit();
}

void DxRenderWindow::ProcessMessages()
{
    MSG msg{};

    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT)
        {
            m_stopRequested.store(true, std::memory_order_release);
            return;
        }

        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

bool DxRenderWindow::BuildFrameDrawList()
{
    return fuserRender::Render();
}

bool DxRenderWindow::RenderFrame()
{
    const auto drawStart = std::chrono::steady_clock::now();

    if (!m_swapChain || !m_d2dRenderTarget || !m_d3dContext || !m_renderTargetView)
        return false;

    const DxWindowConfig cfg = GetConfigSnapshot();
    const float scale = GetFinalScale(cfg);

    const glm::vec4 clearColour = cfg.transparentBackground
        ? glm::vec4(0.0f, 0.0f, 0.0f, 0.0f)
        : cfg.backgroundColour;

    m_d3dContext->OMSetRenderTargets(1, m_renderTargetView.GetAddressOf(), nullptr);

    m_d2dRenderTarget->BeginDraw();
    m_d2dRenderTarget->Clear(ToD2DColour(clearColour));

    RenderDrawCommands(m_renderDrawList, cfg, scale);

    HRESULT hr = m_d2dRenderTarget->EndDraw();
    RecordTiming(
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - drawStart).count(),
        m_drawLastMs,
        m_drawAverageMs,
        m_drawPeakMs);

    if (hr == D2DERR_RECREATE_TARGET)
        return RecreateRenderTargets();

    if (FAILED(hr))
    {
        LogFuserRenderer("Direct2D EndDraw failed. Recreating render targets.");
        return RecreateRenderTargets();
    }

    const auto presentStart = std::chrono::steady_clock::now();
    hr = m_swapChain->Present(cfg.useVSync ? 1 : 0, 0);
    RecordTiming(
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - presentStart).count(),
        m_presentLastMs,
        m_presentAverageMs,
        m_presentPeakMs);

    if (hr == DXGI_STATUS_OCCLUDED)
        return true;

    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
    {
        LogFuserRenderer("DXGI device removed/reset. Recreating device resources.");
        return RecreateDeviceResources();
    }

    if (FAILED(hr))
    {
        LogFuserRenderer("SwapChain Present failed.");
        return false;
    }

    return true;
}

void DxRenderWindow::LimitFrame(std::chrono::steady_clock::time_point frameStart, bool activeScene)
{
    const DxWindowConfig cfg = GetConfigSnapshot();

    if (activeScene && cfg.useVSync)
    {
        m_frameLimiterPrimed = false;
        m_lastFrameLimitFPS = 0;
        return;
    }

    const int targetFPS = activeScene
        ? GetTargetFPS(cfg)
        : std::max(1, cfg.idleFPS);

    if (targetFPS <= 0)
    {
        m_frameLimiterPrimed = false;
        m_lastFrameLimitFPS = 0;
        return;
    }

    using namespace std::chrono;

    const auto frameDuration = duration_cast<steady_clock::duration>(duration<double>(1.0 / static_cast<double>(targetFPS)));

    if (!m_frameLimiterPrimed || m_lastFrameLimitFPS != targetFPS)
    {
        m_nextFrameTime = frameStart + frameDuration;
        m_frameLimiterPrimed = true;
        m_lastFrameLimitFPS = targetFPS;
    }
    else
    {
        m_nextFrameTime += frameDuration;
    }

    const auto now = steady_clock::now();
    if (now > m_nextFrameTime + frameDuration)
        m_nextFrameTime = now + frameDuration;

    SleepUntil(m_nextFrameTime);
}

void DxRenderWindow::SleepUntil(std::chrono::steady_clock::time_point targetTime)
{
    using namespace std::chrono;

    if (m_frameTimer)
    {
        while (!m_stopRequested.load(std::memory_order_acquire))
        {
            const auto now = steady_clock::now();
            if (now >= targetTime)
                return;

            const auto remaining100ns = duration_cast<
                duration<long long, std::ratio<1, 10'000'000>>>(
                    targetTime - now).count();

            LARGE_INTEGER dueTime{};
            dueTime.QuadPart = -(std::max)(1LL, remaining100ns);

            if (!SetWaitableTimer(
                m_frameTimer,
                &dueTime,
                0,
                nullptr,
                nullptr,
                FALSE))
            {
                break;
            }

            const HANDLE timer = m_frameTimer;
            const DWORD result = MsgWaitForMultipleObjectsEx(
                1,
                &timer,
                INFINITE,
                QS_ALLINPUT,
                MWMO_INPUTAVAILABLE);

            if (result == WAIT_OBJECT_0)
                return;

            if (result == WAIT_OBJECT_0 + 1)
            {
                ProcessMessages();
                continue;
            }

            break;
        }
    }

    // Compatibility fallback if waitable-timer creation or arming fails.
    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        const auto now = steady_clock::now();
        if (now >= targetTime)
            return;

        const auto remaining = duration_cast<milliseconds>(targetTime - now);
        const DWORD waitMs = static_cast<DWORD>(
            std::clamp<long long>(remaining.count(), 1, 50));

        const DWORD result = MsgWaitForMultipleObjectsEx(
            0,
            nullptr,
            waitMs,
            QS_ALLINPUT,
            MWMO_INPUTAVAILABLE
        );

        if (result == WAIT_OBJECT_0)
            ProcessMessages();
    }
}

void DxRenderWindow::OnResize(UINT width, UINT height)
{
    if (width == 0 || height == 0)
        return;

    m_windowWidth.store(static_cast<int>(width), std::memory_order_release);
    m_windowHeight.store(static_cast<int>(height), std::memory_order_release);

    if (!m_swapChain || !m_d3dContext)
        return;

    CleanupRenderTargets();

    HRESULT hr = m_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr))
    {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            RecreateDeviceResources();

        return;
    }

    CreateRenderTargets();
}

void DxRenderWindow::PushDrawCommand(DrawCommand&& command)
{
    if (!IsDrawCommandSafe(command))
    {
        const std::uint64_t dropped = g_droppedDrawCommands.fetch_add(1, std::memory_order_relaxed) + 1;

        if (dropped <= 20 || (dropped % 1000) == 0)
        {
            LOGS.logWarn("[FUSER][DX11] Dropped unsafe draw command. Total dropped: " + std::to_string(dropped));
        }

        return;
    }

    m_pendingDrawList.emplace_back(std::move(command));
}

void DxRenderWindow::ReleaseDrawStorageUnlocked()
{
    std::vector<DrawCommand>().swap(m_pendingDrawList);
    std::vector<DrawCommand>().swap(m_renderDrawList);
}

void DxRenderWindow::RenderDrawCommands(const std::vector<DrawCommand>& commands, const DxWindowConfig& cfg, float scale)
{
    if (!m_d2dRenderTarget || !m_solidBrush)
        return;

    if (!IsSafeScale(scale))
        scale = 1.0f;

    const float renderOffsetX = std::clamp(
        std::isfinite(cfg.renderOffsetX) ? cfg.renderOffsetX : 0.0f,
        -500.0f,
        500.0f);
    const float renderOffsetY = std::clamp(
        std::isfinite(cfg.renderOffsetY) ? cfg.renderOffsetY : 0.0f,
        -500.0f,
        500.0f);

    m_d2dRenderTarget->SetTransform(
        D2D1::Matrix3x2F::Translation(renderOffsetX, renderOffsetY));

    for (const DrawCommand& cmd : commands)
    {
        switch (cmd.type)
        {
        case DrawCommandType::Line:
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.colour));
            const float thickness = std::max(0.1f, std::min(cmd.thickness * scale, MAX_DRAW_THICKNESS));
            m_d2dRenderTarget->DrawLine(
                D2D1::Point2F(cmd.x, cmd.y),
                D2D1::Point2F(cmd.x2, cmd.y2),
                m_solidBrush.Get(),
                thickness
            );
            break;
        }

        case DrawCommandType::Rect:
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.colour));
            const float thickness = std::max(0.1f, std::min(cmd.thickness * scale, MAX_DRAW_THICKNESS));
            const D2D1_RECT_F rect = D2D1::RectF(cmd.x, cmd.y, cmd.x + (cmd.w * scale), cmd.y + (cmd.h * scale));
            m_d2dRenderTarget->DrawRectangle(rect, m_solidBrush.Get(), thickness);
            break;
        }

        case DrawCommandType::ScreenRect:
        {
            m_d2dRenderTarget->SetTransform(D2D1::Matrix3x2F::Identity());
            m_solidBrush->SetColor(ToD2DColour(cmd.colour));
            const float thickness = std::max(0.1f, std::min(cmd.thickness, MAX_DRAW_THICKNESS));
            const D2D1_RECT_F rect = D2D1::RectF(cmd.x, cmd.y, cmd.x + cmd.w, cmd.y + cmd.h);
            m_d2dRenderTarget->DrawRectangle(rect, m_solidBrush.Get(), thickness);
            m_d2dRenderTarget->SetTransform(D2D1::Matrix3x2F::Translation(renderOffsetX, renderOffsetY));
            break;
        }

        case DrawCommandType::FilledRect:
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.colour));
            const D2D1_RECT_F rect = D2D1::RectF(cmd.x, cmd.y, cmd.x + (cmd.w * scale), cmd.y + (cmd.h * scale));
            m_d2dRenderTarget->FillRectangle(rect, m_solidBrush.Get());
            break;
        }

        case DrawCommandType::Box:
        {
            const D2D1_RECT_F rect = D2D1::RectF(cmd.x, cmd.y, cmd.x + (cmd.w * scale), cmd.y + (cmd.h * scale));
            const float thickness = std::max(0.1f, std::min(cmd.thickness * scale, MAX_DRAW_THICKNESS));

            if (cmd.filled && Clamp01Safe(cmd.fillColour.a, 0.0f) > 0.0f)
            {
                m_solidBrush->SetColor(ToD2DColour(cmd.fillColour));
                m_d2dRenderTarget->FillRectangle(rect, m_solidBrush.Get());
            }

            m_solidBrush->SetColor(ToD2DColour(cmd.outlineColour));
            m_d2dRenderTarget->DrawRectangle(rect, m_solidBrush.Get(), thickness);
            break;
        }

        case DrawCommandType::Circle:
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.colour));
            const float radius = std::max(0.1f, std::min(cmd.radius * scale, MAX_DRAW_SIZE));
            const float thickness = std::max(0.1f, std::min(cmd.thickness * scale, MAX_DRAW_THICKNESS));
            const D2D1_ELLIPSE ellipse = D2D1::Ellipse(D2D1::Point2F(cmd.x, cmd.y), radius, radius);
            m_d2dRenderTarget->DrawEllipse(ellipse, m_solidBrush.Get(), thickness);
            break;
        }

        case DrawCommandType::FilledCircle:
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.colour));
            const float radius = std::max(0.1f, std::min(cmd.radius * scale, MAX_DRAW_SIZE));
            const D2D1_ELLIPSE ellipse = D2D1::Ellipse(D2D1::Point2F(cmd.x, cmd.y), radius, radius);
            m_d2dRenderTarget->FillEllipse(ellipse, m_solidBrush.Get());
            break;
        }

        case DrawCommandType::Silhouette:
        {
            if (!m_d2dFactory)
                break;

            const auto makeBodyPart = [&](const DxSilhouetteSegment& segment, ComPtr<ID2D1PathGeometry>& result)
            {
                if (FAILED(m_d2dFactory->CreatePathGeometry(result.GetAddressOf())))
                    return false;

                ComPtr<ID2D1GeometrySink> sink;
                if (FAILED(result->Open(sink.GetAddressOf())))
                    return false;

                const float dx = segment.end.x - segment.start.x;
                const float dy = segment.end.y - segment.start.y;
                const float length = std::sqrt(dx * dx + dy * dy);
                const float startRadius = std::min(segment.startRadius * scale, MAX_DRAW_SIZE);
                const float endRadius = std::min(segment.endRadius * scale, MAX_DRAW_SIZE);
                if (length <= 0.001f)
                    return false;

                const glm::vec2 along(dx / length, dy / length);
                const glm::vec2 across(along.y, -along.x);
                const float templateLength = segment.shape == DxSilhouetteShape::Head ? length * scale : length;
                const auto point = [&](float x, float y)
                {
                    return D2D1::Point2F(segment.start.x + across.x * x * startRadius + along.x * y * templateLength,
                        segment.start.y + across.y * x * startRadius + along.y * y * templateLength);
                };
                const auto curve = [&](float x1, float y1, float x2, float y2, float x3, float y3)
                {
                    sink->AddBezier(D2D1::BezierSegment(point(x1, y1), point(x2, y2), point(x3, y3)));
                };

                switch (segment.shape)
                {
                case DxSilhouetteShape::Torso:
                    sink->BeginFigure(point(-0.24f, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(point(0.24f, 0.0f));
                    curve(0.26f, 0.10f, 0.80f, 0.10f, 0.96f, 0.17f);
                    curve(1.05f, 0.27f, 0.96f, 0.43f, 0.85f, 0.58f);
                    curve(0.78f, 0.68f, 0.64f, 0.77f, 0.66f, 0.85f);
                    curve(0.68f, 0.92f, 0.80f, 1.02f, 0.64f, 1.04f);
                    sink->AddLine(point(-0.64f, 1.04f));
                    curve(-0.80f, 1.02f, -0.68f, 0.92f, -0.66f, 0.85f);
                    curve(-0.64f, 0.77f, -0.78f, 0.68f, -0.85f, 0.58f);
                    curve(-0.96f, 0.43f, -1.05f, 0.27f, -0.96f, 0.17f);
                    curve(-0.80f, 0.10f, -0.26f, 0.10f, -0.24f, 0.0f);
                    break;
                case DxSilhouetteShape::Head:
                    sink->BeginFigure(point(0.0f, -1.40f), D2D1_FIGURE_BEGIN_FILLED);
                    curve(0.65f, -1.40f, 1.0f, -0.98f, 1.0f, -0.45f);
                    curve(1.0f, 0.22f, 0.48f, 1.18f, 0.0f, 1.20f);
                    curve(-0.48f, 1.18f, -1.0f, 0.22f, -1.0f, -0.45f);
                    curve(-1.0f, -0.98f, -0.65f, -1.40f, 0.0f, -1.40f);
                    break;
                default:
                {
                    const float tip = endRadius / startRadius;
                    const float bulgeAt = segment.shape == DxSilhouetteShape::UpperLimb ? 0.28f : 0.35f;
                    sink->BeginFigure(point(-0.70f, 0.0f), D2D1_FIGURE_BEGIN_FILLED);
                    curve(-0.55f, -0.05f, 0.55f, -0.05f, 0.70f, 0.0f);
                    curve(1.05f, 0.10f, 1.05f, bulgeAt, 0.92f, 0.48f);
                    curve(0.80f, 0.70f, tip, 0.85f, tip, 1.0f);
                    curve(tip, 1.06f, -tip, 1.06f, -tip, 1.0f);
                    curve(-tip, 0.85f, -0.80f, 0.70f, -0.92f, 0.48f);
                    curve(-1.05f, bulgeAt, -1.05f, 0.10f, -0.70f, 0.0f);
                    break;
                }
                }
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                return SUCCEEDED(sink->Close());
            };

            ComPtr<ID2D1PathGeometry> combined;
            const size_t partCount = cmd.silhouetteSegments.size() + cmd.silhouettePolygons.size();
            for (size_t index = 0; index < partCount; ++index)
            {
                ComPtr<ID2D1PathGeometry> part;
                if (index < cmd.silhouetteSegments.size())
                {
                    if (!makeBodyPart(cmd.silhouetteSegments[index], part)) continue;
                }
                else
                {
                    const auto& polygon = cmd.silhouettePolygons[index - cmd.silhouetteSegments.size()];
                    ComPtr<ID2D1GeometrySink> sink;
                    if (FAILED(m_d2dFactory->CreatePathGeometry(part.GetAddressOf())) ||
                        FAILED(part->Open(sink.GetAddressOf()))) continue;
                    // Points are already projected, just like classic segment anchors.
                    sink->BeginFigure(D2D1::Point2F(polygon[0].x, polygon[0].y), D2D1_FIGURE_BEGIN_FILLED);
                    for (size_t p = 1; p < polygon.size(); ++p)
                        sink->AddLine(D2D1::Point2F(polygon[p].x, polygon[p].y));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (FAILED(sink->Close())) continue;
                }
                if (!combined)
                {
                    combined = std::move(part);
                    continue;
                }

                ComPtr<ID2D1PathGeometry> unionGeometry;
                ComPtr<ID2D1GeometrySink> unionSink;
                if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(unionGeometry.GetAddressOf())) &&
                    SUCCEEDED(unionGeometry->Open(unionSink.GetAddressOf())) &&
                    SUCCEEDED(combined->CombineWithGeometry(part.Get(), D2D1_COMBINE_MODE_UNION, nullptr, 0.25f, unionSink.Get())) &&
                    SUCCEEDED(unionSink->Close()))
                {
                    combined = std::move(unionGeometry);
                }
            }

            if (combined)
            {
                m_solidBrush->SetColor(ToD2DColour(cmd.fillColour));
                m_d2dRenderTarget->FillGeometry(combined.Get(), m_solidBrush.Get());
                if (cmd.outlineColour.a > 0.0f && cmd.thickness > 0.0f)
                {
                    m_solidBrush->SetColor(ToD2DColour(cmd.outlineColour));
                    m_d2dRenderTarget->DrawGeometry(combined.Get(), m_solidBrush.Get(), std::max(0.1f, std::min(cmd.thickness * scale, MAX_DRAW_THICKNESS)));
                }
            }
            break;
        }

        case DrawCommandType::Text:
            RenderTextCommand(cmd, cfg, scale);
            break;

        case DrawCommandType::MarkerWithText:
            RenderMarkerWithTextCommand(cmd, cfg, scale);
            break;
        }
    }

    m_d2dRenderTarget->SetTransform(D2D1::Matrix3x2F::Identity());
}

void DxRenderWindow::RenderTextCommand(const DrawCommand& cmd, const DxWindowConfig& cfg, float scale, const glm::vec2* positionOverride,
    const glm::vec4* outlineColourOverride, bool forceCentered, bool forceVerticalCentered)
{
    if (!m_d2dRenderTarget || !m_solidBrush || !m_dwriteFactory || cmd.text.empty())
        return;

    if (!IsSafeScale(scale))
        scale = 1.0f;

    const std::wstring wideText = Utf8ToWide(cmd.text);
    if (wideText.empty())
        return;

    std::wstring fontName = cmd.fontName.empty() ? cfg.defaultFont.name : cmd.fontName;
    if (fontName.empty())
        fontName = L"Segoe UI";

    const float baseSize = cmd.fontSize > 0.0f ? cmd.fontSize : cfg.defaultFont.size;
    const float scaledSize = baseSize * scale;
    const float finalSize = std::clamp(std::isfinite(scaledSize) ? scaledSize : 12.0f, 1.0f, MAX_FONT_SIZE);

    DWRITE_TEXT_METRICS metrics{};
    IDWriteTextLayout* layout = GetTextLayout(wideText, fontName, finalSize, cfg.defaultFont.bold, cfg.defaultFont.italic, metrics);
    if (!layout)
        return;

    float drawX = positionOverride ? positionOverride->x : cmd.x;
    float drawY = positionOverride ? positionOverride->y : cmd.y;

    if ((cmd.centered || forceCentered) && std::isfinite(metrics.widthIncludingTrailingWhitespace))
        drawX -= metrics.widthIncludingTrailingWhitespace * 0.5f;
    if (forceVerticalCentered && std::isfinite(metrics.height))
        drawY -= metrics.height * 0.5f;

    const float renderOffsetX = std::clamp(
        std::isfinite(cfg.renderOffsetX) ? cfg.renderOffsetX : 0.0f,
        -500.0f,
        500.0f);
    const float renderOffsetY = std::clamp(
        std::isfinite(cfg.renderOffsetY) ? cfg.renderOffsetY : 0.0f,
        -500.0f,
        500.0f);

    drawX = std::round(drawX + renderOffsetX) - renderOffsetX;
    drawY = std::round(drawY + renderOffsetY) - renderOffsetY;

    if (!IsSafeCoord(drawX) || !IsSafeCoord(drawY))
        return;

    const glm::vec4& outlineColour = outlineColourOverride ? *outlineColourOverride : cmd.outlineColour;

    if (cmd.shadowed)
    {
        const float shadowOffset = std::max(1.0f, cmd.shadowOffset * scale);
        m_solidBrush->SetColor(ToD2DColour(outlineColour));
        m_d2dRenderTarget->DrawTextLayout(
            D2D1::Point2F(drawX + shadowOffset, drawY + shadowOffset),
            layout,
            m_solidBrush.Get(),
            D2D1_DRAW_TEXT_OPTIONS_NONE);
    }

    if (cmd.outlined)
    {
        const float outlineOffset = std::max(1.0f, std::round(scale));
        const std::array<D2D1_POINT_2F, 4> offsets =
        {
            D2D1::Point2F(-outlineOffset, 0.0f),
            D2D1::Point2F(outlineOffset, 0.0f),
            D2D1::Point2F(0.0f, -outlineOffset),
            D2D1::Point2F(0.0f, outlineOffset)
        };

        m_solidBrush->SetColor(ToD2DColour(outlineColour));

        for (const D2D1_POINT_2F& offset : offsets)
        {
            m_d2dRenderTarget->DrawTextLayout(
                D2D1::Point2F(drawX + offset.x, drawY + offset.y),
                layout,
                m_solidBrush.Get(),
                D2D1_DRAW_TEXT_OPTIONS_NONE
            );
        }
    }

    m_solidBrush->SetColor(ToD2DColour(cmd.textColour));
    m_d2dRenderTarget->DrawTextLayout(
        D2D1::Point2F(drawX, drawY),
        layout,
        m_solidBrush.Get(),
        D2D1_DRAW_TEXT_OPTIONS_NONE
    );
}

void DxRenderWindow::RenderMarkerWithTextCommand(const DrawCommand& cmd, const DxWindowConfig& cfg, float scale)
{
    if (!m_d2dRenderTarget || !m_solidBrush)
        return;

    if (!IsSafeScale(scale))
        scale = 1.0f;

    const float markerSize = std::max(1.0f, std::min(cmd.markerSize * scale, MAX_DRAW_SIZE));
    const float half = markerSize * 0.5f;
    const float thickness = std::max(0.1f, std::min(cmd.thickness * scale, MAX_DRAW_THICKNESS));

    const bool hasFill = Clamp01Safe(cmd.fillColour.a, 0.0f) > 0.0f;
    if (cmd.markerShape == MarkerShape::SkullCrossbones)
    {
        DrawCommand glyphCommand = cmd;
        glyphCommand.text = ICON_FA_SKULL_CROSSBONES;
        glyphCommand.fontName = FONT_AWESOME_FAMILY;
        glyphCommand.fontSize = cmd.markerSize;
        glyphCommand.textColour = cmd.fillColour;
        glyphCommand.outlined = Clamp01Safe(cmd.outlineColour.a, 0.0f) > 0.0f;
        glyphCommand.shadowed = false;
        const glm::vec2 glyphPosition(cmd.x, cmd.y);
        RenderTextCommand(glyphCommand, cfg, scale, &glyphPosition, &cmd.outlineColour, true, true);
    }
    else if (cmd.markerShape == MarkerShape::Cross || cmd.markerShape == MarkerShape::X)
    {
        const bool diagonal = cmd.markerShape == MarkerShape::X;
        const D2D1_POINT_2F firstStart = diagonal ? D2D1::Point2F(cmd.x - half, cmd.y - half) : D2D1::Point2F(cmd.x - half, cmd.y);
        const D2D1_POINT_2F firstEnd = diagonal ? D2D1::Point2F(cmd.x + half, cmd.y + half) : D2D1::Point2F(cmd.x + half, cmd.y);
        const D2D1_POINT_2F secondStart = diagonal ? D2D1::Point2F(cmd.x + half, cmd.y - half) : D2D1::Point2F(cmd.x, cmd.y - half);
        const D2D1_POINT_2F secondEnd = diagonal ? D2D1::Point2F(cmd.x - half, cmd.y + half) : D2D1::Point2F(cmd.x, cmd.y + half);
        if (Clamp01Safe(cmd.outlineColour.a, 0.0f) > 0.0f)
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.outlineColour));
            m_d2dRenderTarget->DrawLine(firstStart, firstEnd, m_solidBrush.Get(), thickness + (2.0f * scale));
            m_d2dRenderTarget->DrawLine(secondStart, secondEnd, m_solidBrush.Get(), thickness + (2.0f * scale));
        }
        m_solidBrush->SetColor(ToD2DColour(cmd.fillColour));
        m_d2dRenderTarget->DrawLine(firstStart, firstEnd, m_solidBrush.Get(), thickness);
        m_d2dRenderTarget->DrawLine(secondStart, secondEnd, m_solidBrush.Get(), thickness);
    }
    else if (cmd.markerShape == MarkerShape::Circle)
    {
        const D2D1_ELLIPSE ellipse = D2D1::Ellipse(D2D1::Point2F(cmd.x, cmd.y), half, half);
        if (hasFill)
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.fillColour));
            m_d2dRenderTarget->FillEllipse(ellipse, m_solidBrush.Get());
        }
        if (Clamp01Safe(cmd.outlineColour.a, 0.0f) > 0.0f)
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.outlineColour));
            m_d2dRenderTarget->DrawEllipse(ellipse, m_solidBrush.Get(), thickness);
        }
    }
    else if (cmd.markerShape == MarkerShape::Square)
    {
        const D2D1_RECT_F markerRect = D2D1::RectF(cmd.x - half, cmd.y - half, cmd.x + half, cmd.y + half);
        if (hasFill)
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.fillColour));
            m_d2dRenderTarget->FillRectangle(markerRect, m_solidBrush.Get());
        }
        if (Clamp01Safe(cmd.outlineColour.a, 0.0f) > 0.0f)
        {
            m_solidBrush->SetColor(ToD2DColour(cmd.outlineColour));
            m_d2dRenderTarget->DrawRectangle(markerRect, m_solidBrush.Get(), thickness);
        }
    }
    else
    {
        ID2D1PathGeometry* geometry = GetMarkerGeometry(cmd.markerShape);
        if (geometry)
        {
            const float renderOffsetX = std::clamp(std::isfinite(cfg.renderOffsetX) ? cfg.renderOffsetX : 0.0f, -500.0f, 500.0f);
            const float renderOffsetY = std::clamp(std::isfinite(cfg.renderOffsetY) ? cfg.renderOffsetY : 0.0f, -500.0f, 500.0f);
            const D2D1_MATRIX_3X2_F markerTransform = D2D1::Matrix3x2F::Scale(half, half) *
                D2D1::Matrix3x2F::Translation(cmd.x + renderOffsetX, cmd.y + renderOffsetY);
            m_d2dRenderTarget->SetTransform(markerTransform);

            if (hasFill)
            {
                m_solidBrush->SetColor(ToD2DColour(cmd.fillColour));
                m_d2dRenderTarget->FillGeometry(geometry, m_solidBrush.Get());
            }
            if (Clamp01Safe(cmd.outlineColour.a, 0.0f) > 0.0f)
            {
                m_solidBrush->SetColor(ToD2DColour(cmd.outlineColour));
                m_d2dRenderTarget->DrawGeometry(geometry, m_solidBrush.Get(), thickness / half);
            }

            m_d2dRenderTarget->SetTransform(D2D1::Matrix3x2F::Translation(renderOffsetX, renderOffsetY));
        }
    }

    if (!cmd.text.empty())
    {
        const glm::vec2 textPosition(cmd.x, cmd.y + half + (cmd.textOffsetY * scale));
        RenderTextCommand(cmd, cfg, scale, &textPosition, &cmd.colour, true);
    }
}

DxWindowConfig DxRenderWindow::GetConfigSnapshot() const
{
    const std::shared_ptr<const DxWindowConfig> snapshot =
        m_configSnapshot.load(std::memory_order_acquire);

    return snapshot ? *snapshot : DxWindowConfig{};
}

float DxRenderWindow::GetDpiScaleForWindow(HWND hwnd) const
{
    if (!hwnd)
        return 1.0f;

    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static const GetDpiForWindowFn getDpiForWindow = []()
        {
            const HMODULE user32 = GetModuleHandleW(L"user32.dll");
            return user32
                ? reinterpret_cast<GetDpiForWindowFn>(
                    GetProcAddress(user32, "GetDpiForWindow"))
                : nullptr;
        }();

    if (getDpiForWindow)
    {
        const UINT windowDpi = getDpiForWindow(hwnd);
        if (windowDpi > 0)
            return static_cast<float>(windowDpi) / 96.0f;
    }

    HDC hdc = GetDC(hwnd);
    if (!hdc)
        return 1.0f;

    const int dpiX = GetDeviceCaps(hdc, LOGPIXELSX);
    ReleaseDC(hwnd, hdc);

    if (dpiX <= 0)
        return 1.0f;

    return static_cast<float>(dpiX) / 96.0f;
}

float DxRenderWindow::GetFinalScale(const DxWindowConfig& cfg) const
{
    float scale = std::isfinite(cfg.renderScale) ? cfg.renderScale : 1.0f;
    scale = std::clamp(scale, 0.05f, 100.0f);

    if (cfg.useDpiScale)
    {
        float dpiScale = m_dpiScale.load(std::memory_order_acquire);
        dpiScale = std::isfinite(dpiScale) ? dpiScale : 1.0f;
        scale *= std::clamp(dpiScale, 0.05f, 8.0f);
    }

    return std::clamp(scale, 0.05f, 100.0f);
}

int DxRenderWindow::GetTargetFPS(const DxWindowConfig& cfg) const
{
    if (cfg.useMonitorRefreshRate)
        return std::max(1, m_selectedRefreshRate.load(std::memory_order_acquire));

    return std::max(1, cfg.maxFPS);
}

IDWriteTextFormat* DxRenderWindow::GetTextFormat(const std::wstring& fontName, float size, bool bold, bool italic)
{
    if (!m_dwriteFactory)
        return nullptr;

    if (m_textFormatCache.size() > MAX_TEXT_FORMAT_CACHE)
        m_textFormatCache.clear();

    const int sizeKey = static_cast<int>(std::round(size * 10.0f));

    std::wstringstream ss;
    ss << fontName << L"|" << sizeKey << L"|" << (bold ? L"b" : L"n") << L"|" << (italic ? L"i" : L"r");
    const std::wstring key = ss.str();

    auto it = m_textFormatCache.find(key);
    if (it != m_textFormatCache.end())
        return it->second.Get();

    const DWRITE_FONT_WEIGHT weight = bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    const DWRITE_FONT_STYLE style = italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;

    ComPtr<IDWriteTextFormat> format;
    IDWriteFontCollection* fontCollection = fontName == FONT_AWESOME_FAMILY ? m_fontAwesomeCollection.Get() : nullptr;
    HRESULT hr = m_dwriteFactory->CreateTextFormat(
        fontName.c_str(),
        fontCollection,
        weight,
        style,
        DWRITE_FONT_STRETCH_NORMAL,
        size,
        L"",
        format.GetAddressOf()
    );

    if (FAILED(hr))
        return nullptr;

    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);

    IDWriteTextFormat* raw = format.Get();
    m_textFormatCache.emplace(key, std::move(format));
    return raw;
}

IDWriteTextLayout* DxRenderWindow::GetTextLayout(const std::wstring& text, const std::wstring& fontName, float size, bool bold, bool italic,
    DWRITE_TEXT_METRICS& metrics)
{
    if (!m_dwriteFactory || text.empty())
        return nullptr;

    const int sizeKey = static_cast<int>(std::round(size * 10.0f));
    std::wstring key;
    key.reserve(fontName.size() + text.size() + 32);
    key.append(fontName);
    key.push_back(L'\0');
    key.append(std::to_wstring(sizeKey));
    key.push_back(bold ? L'b' : L'n');
    key.push_back(italic ? L'i' : L'r');
    key.push_back(L'\0');
    key.append(text);

    auto existing = m_textLayoutCache.find(key);
    if (existing != m_textLayoutCache.end())
    {
        existing->second.lastUsed = ++m_textLayoutUseCounter;
        metrics = existing->second.metrics;
        return existing->second.layout.Get();
    }

    IDWriteTextFormat* format = GetTextFormat(fontName, size, bold, italic);
    if (!format)
        return nullptr;

    CachedTextLayout cached{};
    HRESULT hr = m_dwriteFactory->CreateTextLayout(
        text.c_str(),
        static_cast<UINT32>(text.size()),
        format,
        4096.0f,
        4096.0f,
        cached.layout.GetAddressOf());
    if (FAILED(hr) || !cached.layout)
        return nullptr;

    hr = cached.layout->GetMetrics(&cached.metrics);
    if (FAILED(hr))
        return nullptr;

    if (m_textLayoutCache.size() >= MAX_TEXT_LAYOUT_CACHE)
    {
        const auto oldest = std::min_element(
            m_textLayoutCache.begin(),
            m_textLayoutCache.end(),
            [](const auto& left, const auto& right)
            {
                return left.second.lastUsed < right.second.lastUsed;
            });
        if (oldest != m_textLayoutCache.end())
            m_textLayoutCache.erase(oldest);
    }

    cached.lastUsed = ++m_textLayoutUseCounter;
    metrics = cached.metrics;
    IDWriteTextLayout* raw = cached.layout.Get();
    m_textLayoutCache.emplace(std::move(key), std::move(cached));
    return raw;
}

ID2D1PathGeometry* DxRenderWindow::GetMarkerGeometry(MarkerShape shape)
{
    if (!m_d2dFactory)
        return nullptr;

    ComPtr<ID2D1PathGeometry>& cachedGeometry = shape == MarkerShape::Triangle
        ? m_triangleMarkerGeometry
        : m_diamondMarkerGeometry;
    if (cachedGeometry)
        return cachedGeometry.Get();

    ComPtr<ID2D1PathGeometry> geometry;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(m_d2dFactory->CreatePathGeometry(geometry.GetAddressOf())) ||
        FAILED(geometry->Open(sink.GetAddressOf())))
    {
        return nullptr;
    }

    sink->BeginFigure(D2D1::Point2F(0.0f, -1.0f), D2D1_FIGURE_BEGIN_FILLED);
    if (shape == MarkerShape::Triangle)
    {
        const D2D1_POINT_2F points[] = {D2D1::Point2F(1.0f, 1.0f), D2D1::Point2F(-1.0f, 1.0f)};
        sink->AddLines(points, ARRAYSIZE(points));
    }
    else
    {
        const D2D1_POINT_2F points[] = {D2D1::Point2F(1.0f, 0.0f), D2D1::Point2F(0.0f, 1.0f), D2D1::Point2F(-1.0f, 0.0f)};
        sink->AddLines(points, ARRAYSIZE(points));
    }
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close()))
        return nullptr;

    cachedGeometry = std::move(geometry);
    return cachedGeometry.Get();
}

std::wstring DxRenderWindow::Utf8ToWide(const std::string& text)
{
    if (text.empty())
        return L"";

    int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0)
        return L"";

    std::wstring result(static_cast<std::size_t>(needed), L'\0');
    int written = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), needed);
    if (written <= 0)
        return L"";

    result.resize(static_cast<std::size_t>(written));
    return result;
}

D2D1_COLOR_F DxRenderWindow::ToD2DColour(const glm::vec4& colour)
{
    return D2D1::ColorF(
        Clamp01Safe(colour.r, 0.0f),
        Clamp01Safe(colour.g, 0.0f),
        Clamp01Safe(colour.b, 0.0f),
        Clamp01Safe(colour.a, 1.0f)
    );
}

LRESULT CALLBACK DxRenderWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    DxRenderWindow* self = nullptr;

    if (msg == WM_NCCREATE)
    {
        CREATESTRUCTW* createStruct = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<DxRenderWindow*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    else
    {
        self = reinterpret_cast<DxRenderWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self)
    {
        switch (msg)
        {
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED)
                self->OnResize(LOWORD(lParam), HIWORD(lParam));
            return 0;

        case WM_DPICHANGED:
        {
            const UINT dpiX = LOWORD(wParam);
            const float dpiScale = dpiX > 0
                ? static_cast<float>(dpiX) / 96.0f
                : self->GetDpiScaleForWindow(hwnd);

            self->m_dpiScale.store(dpiScale, std::memory_order_release);

            const RECT* suggestedRect = reinterpret_cast<const RECT*>(lParam);
            if (suggestedRect)
            {
                SetWindowPos(
                    hwnd,
                    nullptr,
                    suggestedRect->left,
                    suggestedRect->top,
                    suggestedRect->right - suggestedRect->left,
                    suggestedRect->bottom - suggestedRect->top,
                    SWP_NOACTIVATE | SWP_NOZORDER);
            }
            return 0;
        }

        case WM_CLOSE:
            self->m_stopRequested.store(true, std::memory_order_release);
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            self->m_hwnd.compare_exchange_strong(hwnd, nullptr, std::memory_order_acq_rel);
            PostQuitMessage(0);
            return 0;

        case WM_NCDESTROY:
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            break;
        }
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

BOOL CALLBACK DxRenderWindow::MonitorEnumProc(HMONITOR hMonitor, HDC, LPRECT, LPARAM dwData)
{
    auto* monitors = reinterpret_cast<std::vector<DxMonitorInfo>*>(dwData);
    if (!monitors)
        return TRUE;

    MONITORINFOEXW monitorInfo{};
    monitorInfo.cbSize = sizeof(MONITORINFOEXW);

    if (!GetMonitorInfoW(hMonitor, &monitorInfo))
        return TRUE;

    DxMonitorInfo info{};
    info.index = static_cast<int>(monitors->size());
    info.deviceName = monitorInfo.szDevice;
    info.x = monitorInfo.rcMonitor.left;
    info.y = monitorInfo.rcMonitor.top;
    info.width = monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left;
    info.height = monitorInfo.rcMonitor.bottom - monitorInfo.rcMonitor.top;
    info.primary = (monitorInfo.dwFlags & MONITORINFOF_PRIMARY) != 0;

    DEVMODEW devMode{};
    devMode.dmSize = sizeof(DEVMODEW);

    if (EnumDisplaySettingsW(monitorInfo.szDevice, ENUM_CURRENT_SETTINGS, &devMode))
    {
        if (devMode.dmDisplayFrequency > 0)
            info.refreshRate = static_cast<int>(devMode.dmDisplayFrequency);
    }

    DISPLAY_DEVICEW displayDevice{};
    displayDevice.cb = sizeof(DISPLAY_DEVICEW);

    if (EnumDisplayDevicesW(monitorInfo.szDevice, 0, &displayDevice, 0))
        info.name = displayDevice.DeviceString;

    if (info.name.empty())
        info.name = monitorInfo.szDevice;

    monitors->push_back(std::move(info));
    return TRUE;
}
