#include "window/live2d_overlay.h"

#include "V2/Model.hpp"
#include "V2/Renderer/D3DRenderer.hpp"
#include "window/candidate_animation_scheduler.h"
#include "window/ime_windows.h"
#include "Log.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <shellscalingapi.h>
#include <windowsx.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <random>
#include <string>
#include <vector>
#include <wrl/client.h>

namespace LiveSDHost
{
namespace
{
constexpr wchar_t kWindowClass[] = L"MetasequoiaLive2D";
constexpr UINT kFrameMessage = WM_APP + 0x4C0;
constexpr auto kFrameInterval = std::chrono::milliseconds(33);
constexpr double kLogicalHeightDip = 450.0;
constexpr double kMaxWorkHeightFraction = 0.54;
constexpr double kModelAspect = 1510.0 / 2850.0;
constexpr double kCornerInsetXDip = 2.0;
constexpr double kCornerInsetYDip = 0.0;
constexpr float kFootAlignOffsetNdc = -0.1066667f;

using Microsoft::WRL::ComPtr;

std::wstring Widen(const std::string &path)
{
    return std::filesystem::u8path(path).wstring();
}

float Clamp(float value, float minimum, float maximum)
{
    return (std::max)(minimum, (std::min)(maximum, value));
}
} // namespace

Live2DPlacement CalculateLive2DPlacement(const RECT &workArea, UINT dpiX, UINT dpiY)
{
    const double scaleX = (std::max)(dpiX, 1U) / 96.0;
    const double scaleY = (std::max)(dpiY, 1U) / 96.0;
    const double workWidthDip = (workArea.right - workArea.left) / scaleX;
    const double workHeightDip = (workArea.bottom - workArea.top) / scaleY;
    double logicalHeight = (std::min)(kLogicalHeightDip, workHeightDip * kMaxWorkHeightFraction);
    double logicalWidth = logicalHeight * kModelAspect;
    if (logicalWidth > workWidthDip - kCornerInsetXDip * 2.0)
    {
        logicalWidth = (std::max)(1.0, workWidthDip - kCornerInsetXDip * 2.0);
        logicalHeight = logicalWidth / kModelAspect;
    }
    logicalHeight = (std::max)(logicalHeight, 1.0);
    const int width = (std::max)(1, static_cast<int>(std::lround(logicalWidth * scaleX)));
    const int height = (std::max)(1, static_cast<int>(std::lround(logicalHeight * scaleY)));
    const int marginX = static_cast<int>(std::lround(kCornerInsetXDip * scaleX));
    const int marginY = static_cast<int>(std::lround(kCornerInsetYDip * scaleY));
    return {workArea.right - width - marginX, workArea.bottom - height - marginY, width, height};
}

struct Live2DOverlay::Impl
{
    HWND window = nullptr;
    ContextMenuHandler contextMenu;
    std::wstring modelPath;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    HDC bitmapDC = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ previousBitmap = nullptr;
    BYTE *bits = nullptr;
    ComPtr<ID3D11Texture2D> backBuffer;
    ComPtr<ID3D11RenderTargetView> renderTarget;
    ComPtr<ID3D11Texture2D> staging;
    std::unique_ptr<Live2D::V2::Model> model;
    Live2D::V2::D3DRenderer *renderer = nullptr;
    HMONITOR monitor = nullptr;

    CandidateAnimationScheduler scheduler;
    std::chrono::steady_clock::time_point frameDeadline{};
    int width_ = 1;
    int height_ = 1;

    float gazeX = 0.0f;
    float gazeY = 0.0f;
    std::chrono::steady_clock::time_point lastFrame{};
    std::array<const char *, 2> baseIdleMotions{{"idle01", "idle02"}};
    std::array<const char *, 9> idleGestures{{"smile01", "wink01", "nod01", "idle02", "smile02", "smile03",
                                             "nod02", "shame01", "serious01"}};
    std::array<const char *, 5> idleExpressions{{"smile01", "f01", "idle01", "f02", "shame01"}};
    size_t baseIdleIndex = 0;
    std::chrono::steady_clock::time_point baseIdleStartedAt{};
    bool idleGestureActive = false;
    std::minstd_rand idleRandom{std::random_device{}()};
    std::chrono::steady_clock::time_point nextIdleGestureAt{};
    std::chrono::steady_clock::time_point nextIdleExpressionAt{};

    ~Impl()
    {
        if (window)
            DestroyWindow(window);
    }

    void ReleaseGraphics()
    {
        scheduler.Cancel();
        frameDeadline = {};
        model.reset();
        renderer = nullptr;
        staging.Reset();
        renderTarget.Reset();
        backBuffer.Reset();
        ReleaseBitmap();
        context.Reset();
        device.Reset();

        width_ = 1;
        height_ = 1;

    }

    bool CreateDevice()
    {
        constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
        D3D_FEATURE_LEVEL actual = D3D_FEATURE_LEVEL_11_0;
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED;
        HRESULT result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                           ARRAYSIZE(levels), D3D11_SDK_VERSION, device.GetAddressOf(), &actual,
                                           context.GetAddressOf());
        if (FAILED(result))
            result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, ARRAYSIZE(levels),
                                       D3D11_SDK_VERSION, device.GetAddressOf(), &actual, context.GetAddressOf());
        return SUCCEEDED(result);
    }

    void PlaceOnMonitor()
    {
        if (!monitor)
        {
            POINT cursor{};
            GetCursorPos(&cursor);
            monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        }
        MONITORINFO info{sizeof(info)};
        if (!GetMonitorInfoW(monitor, &info))
        {
            monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            if (!GetMonitorInfoW(monitor, &info))
                return;
        }
        UINT dpiX = 96;
        UINT dpiY = 96;
        GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
        const auto placement = CalculateLive2DPlacement(info.rcWork, dpiX, dpiY);
        SetWindowPos(window, HWND_TOPMOST, placement.x, placement.y, placement.width, placement.height,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    bool ResizeTargets()
    {
        RECT bounds{};
        if (!GetClientRect(window, &bounds))
            return false;
        const int width = (std::max)(1, static_cast<int>(bounds.right - bounds.left));
        const int height = (std::max)(1, static_cast<int>(bounds.bottom - bounds.top));
        if (width == width_ && height == height_ && renderTarget)
            return true;

        if (renderTarget && width == width_ && height == height_)
            return true;
        D3D11_TEXTURE2D_DESC texture{};
        texture.Width = width;
        texture.Height = height;
        texture.MipLevels = 1;
        texture.ArraySize = 1;
        texture.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        texture.SampleDesc.Count = 1;
        texture.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(device->CreateTexture2D(&texture, nullptr, backBuffer.ReleaseAndGetAddressOf())) ||
            FAILED(device->CreateRenderTargetView(backBuffer.Get(), nullptr, renderTarget.ReleaseAndGetAddressOf())))
            return false;
        D3D11_TEXTURE2D_DESC stagingDescription{};
        backBuffer->GetDesc(&stagingDescription);
        stagingDescription.Usage = D3D11_USAGE_STAGING;
        stagingDescription.BindFlags = 0;
        stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stagingDescription.MiscFlags = 0;
        if (FAILED(device->CreateTexture2D(&stagingDescription, nullptr, staging.ReleaseAndGetAddressOf())))
            return false;
        ReleaseBitmap();
        BITMAPINFO bitmapInfo{};
        bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bitmapInfo.bmiHeader.biWidth = width;
        bitmapInfo.bmiHeader.biHeight = -height;
        bitmapInfo.bmiHeader.biPlanes = 1;
        bitmapInfo.bmiHeader.biBitCount = 32;
        bitmapInfo.bmiHeader.biCompression = BI_RGB;
        bitmapDC = CreateCompatibleDC(nullptr);
        bitmap = CreateDIBSection(bitmapDC, &bitmapInfo, DIB_RGB_COLORS, reinterpret_cast<void **>(&bits), nullptr, 0);
        if (!bitmapDC || !bitmap)
            return false;
        previousBitmap = SelectObject(bitmapDC, bitmap);
        width_ = width;
        height_ = height;
        renderer->Resize(width, height);
        model->Resize(width, height);
        float canvasWidth, canvasHeight;
        model->GetCanvasSize(canvasWidth, canvasHeight);
        if (canvasWidth <= 0 || canvasHeight <= 0)
            return false;
        // Use the private-2023 player's portrait crop in model-pixel coordinates.
        const float scale = (std::min)(width / 1510.0f, height / 2850.0f);
        model->SetScale(scale / (std::min)(width / canvasWidth, height / canvasHeight));
        model->SetOffset((canvasWidth * 0.5f - 1007.0f) * scale * 2 / width,
                         (1643.0f - canvasHeight * 0.5f) * scale * 2 / height + kFootAlignOffsetNdc);
        return true;
    }

    void ReleaseBitmap()
    {
        if (previousBitmap)
            SelectObject(bitmapDC, previousBitmap);
        if (bitmap)
            DeleteObject(bitmap);
        if (bitmapDC)
            DeleteDC(bitmapDC);
        previousBitmap = nullptr;
        bitmapDC = nullptr;
        bitmap = nullptr;
        bits = nullptr;
    }

    void PresentLayer()
    {
        if (!bits || !staging || !backBuffer)
            return;
        context->CopyResource(staging.Get(), backBuffer.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return;
        for (int y = 0; y < height_; ++y)
        {
            const auto *row = static_cast<const BYTE *>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
            std::memcpy(bits + static_cast<size_t>(y) * width_ * 4, row, width_ * 4);
        }
        context->Unmap(staging.Get(), 0);
        SIZE size{width_, height_};
        POINT origin{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(window, nullptr, nullptr, &size, bitmapDC, &origin, 0, &blend, ULW_ALPHA);
    }

    void UpdateGaze(float deltaSeconds)
    {
        POINT cursor{};
        if (!GetCursorPos(&cursor))
            return;
        RECT bounds{0, 0, width_, height_};
        POINT topLeft{bounds.left, bounds.top};
        POINT bottomRight{bounds.right, bounds.bottom};
        ClientToScreen(window, &topLeft);
        ClientToScreen(window, &bottomRight);
        bounds = {topLeft.x, topLeft.y, bottomRight.x, bottomRight.y};
        const float centerX = (bounds.left + bounds.right) * 0.5f;
        const float eyeY = bounds.top + height_ * 0.19f;
        const float dx = cursor.x - centerX;
        const float dy = eyeY - cursor.y;
        const float distance = (std::max)(width_ * 0.5f, std::hypot(dx, dy));
        const float targetX = dx / distance;
        const float targetY = dy / distance;
        const float blend = 1.0f - std::exp(-deltaSeconds * 12.0f);
        gazeX += (targetX - gazeX) * blend;
        gazeY += (targetY - gazeY) * blend;
        model->SetParameterValue("PARAM_EYE_BALL_X", gazeX);
        model->SetParameterValue("PARAM_EYE_BALL_Y", gazeY);
    }

    void StartBaseIdle()
    {
        model->StartMotion(baseIdleMotions[baseIdleIndex], 0, Live2D::MotionPriority::MotionPrioForce);
        baseIdleIndex = (baseIdleIndex + 1) % baseIdleMotions.size();
        baseIdleStartedAt = std::chrono::steady_clock::now();
    }

    void ScheduleNextIdleGesture(std::chrono::steady_clock::time_point now)
    {
        nextIdleGestureAt = now + std::chrono::seconds(8 + static_cast<int>(idleRandom() % 9));
    }

    void ScheduleNextIdleExpression(std::chrono::steady_clock::time_point now)
    {
        nextIdleExpressionAt = now + std::chrono::seconds(12 + static_cast<int>(idleRandom() % 11));
    }

    void UpdateIdleMotion(std::chrono::steady_clock::time_point now)
    {
        if (model->IsMotionFinished())
        {
            if (idleGestureActive)
            {
                idleGestureActive = false;
                ScheduleNextIdleGesture(now);
            }
            StartBaseIdle();
        }
        if (!idleGestureActive && now - baseIdleStartedAt >= std::chrono::seconds(3) &&
            now >= nextIdleGestureAt)
        {
            const auto gesture = idleGestures[static_cast<size_t>(idleRandom() % idleGestures.size())];
            model->StartMotion(gesture, 0, Live2D::MotionPriority::MotionPrioForce);
            idleGestureActive = true;
            nextIdleGestureAt = now + std::chrono::seconds(20 + static_cast<int>(idleRandom() % 11));
        }
        if (!idleGestureActive && now >= nextIdleExpressionAt)
        {
            const auto expression = idleExpressions[static_cast<size_t>(idleRandom() % idleExpressions.size())];
            model->SetExpression(expression, 2800.0f);
            ScheduleNextIdleExpression(now);
        }
    }

    void ScheduleNextFrame()
    {
        const auto now = std::chrono::steady_clock::now();
        if (frameDeadline.time_since_epoch().count() == 0)
            frameDeadline = now + kFrameInterval;
        else if (frameDeadline <= now)
            frameDeadline += kFrameInterval * ((now - frameDeadline) / kFrameInterval + 1);
        scheduler.Schedule(frameDeadline);
    }

    void RenderFrame()
    {
        if (!model || !renderer || !renderTarget)
            return;
        const auto now = std::chrono::steady_clock::now();
        float deltaSeconds = 0.016f;
        if (lastFrame.time_since_epoch().count())
            deltaSeconds = std::chrono::duration<float>(now - lastFrame).count();
        lastFrame = now;
        deltaSeconds = Clamp(deltaSeconds, 0.001f, 0.05f);
        model->Update(deltaSeconds);
        UpdateIdleMotion(now);
        UpdateGaze(deltaSeconds);
        renderer->SetRenderTarget(renderTarget.Get(), width_, height_);
        const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        context->OMSetRenderTargets(1, renderTarget.GetAddressOf(), nullptr);
        context->ClearRenderTargetView(renderTarget.Get(), clear);
        model->Draw();
        PresentLayer();
        ScheduleNextFrame();
    }

    bool HitTest(POINT screenPoint) const
    {
        if (!window || !IsWindowVisible(window))
            return false;
        POINT point = screenPoint;
        ScreenToClient(window, &point);
        if (point.x < 0 || point.y < 0 || point.x >= width_ || point.y >= height_)
            return false;
        return bits && bits[(static_cast<size_t>(point.y) * width_ + point.x) * 4 + 3] > 16;
    }
};

Live2DOverlay::Live2DOverlay() = default;
Live2DOverlay::~Live2DOverlay() = default;

bool Live2DOverlay::Open(const std::wstring &modelPath, ContextMenuHandler contextMenu)
{
#ifdef _DEBUG
    Live2D::Common::Log::EnableLive2DLog(true);
#else
    Live2D::Common::Log::EnableLive2DLog(false);
#endif
    Close();
    impl_ = std::make_unique<Impl>();
    impl_->modelPath = modelPath;
    impl_->contextMenu = std::move(contextMenu);
    POINT cursor{};
    GetCursorPos(&cursor);
    impl_->monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        impl_.reset();
        return false;
    }
    impl_->window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
                                    kWindowClass, L"Kasumi Live2D", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                    instance, impl_.get());
    if (!impl_->window)
    {
        impl_.reset();
        return false;
    }
    SetWindowLongPtrW(impl_->window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(impl_.get()));
    if (!impl_->CreateDevice())
    {
        impl_.reset();
        return false;
    }
    impl_->PlaceOnMonitor();
    impl_->model = std::make_unique<Live2D::V2::Model>();
    const std::string utf8Path = std::filesystem::path(modelPath).u8string();
    impl_->model->LoadModelJson(utf8Path.c_str(), false);
    if (impl_->model->GetDrawableCount() <= 0)
    {
        impl_.reset();
        return false;
    }
    impl_->model->CreateRenderer();
    impl_->renderer = static_cast<Live2D::V2::D3DRenderer *>(impl_->model->GetRenderer());
    if (!impl_->renderer ||
        !impl_->renderer->Initialize(impl_->device, impl_->context))
    {
        impl_.reset();
        return false;
    }
    std::vector<std::wstring> textures;
    const std::filesystem::path home = std::filesystem::u8path(impl_->model->GetModelHomeDir());
    for (const auto &texture : impl_->model->GetTexturePaths())
        textures.push_back((home / std::filesystem::u8path(texture)).wstring());
    if (!impl_->renderer->LoadTextures(textures))
    {
        impl_.reset();
        return false;
    }
    if (!impl_->ResizeTargets())
    {
        impl_.reset();
        return false;
    }
    const auto idleNow = std::chrono::steady_clock::now();
    impl_->model->StartMotion("idle01", 0, Live2D::MotionPriority::MotionPrioForce);
    impl_->baseIdleIndex = 1;
    impl_->baseIdleStartedAt = idleNow;
    impl_->ScheduleNextIdleGesture(idleNow);
    impl_->ScheduleNextIdleExpression(idleNow);
    impl_->scheduler.Bind(impl_->window, kFrameMessage);
    impl_->RenderFrame();
    ShowWindow(impl_->window, SW_SHOWNOACTIVATE);
    return true;
}

void Live2DOverlay::Close()
{
    if (impl_)
        impl_.reset();
}

bool Live2DOverlay::IsOpen() const
{
    return impl_ && impl_->window && IsWindowVisible(impl_->window);
}

void Live2DOverlay::Render()
{
    if (impl_)
        impl_->RenderFrame();
}

HWND Live2DOverlay::GetWindow() const
{
    return impl_ ? impl_->window : nullptr;
}

LRESULT CALLBACK Live2DOverlay::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    auto *impl = reinterpret_cast<Impl *>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!impl)
        return DefWindowProcW(hwnd, message, wParam, lParam);
    switch (message)
    {
    case WM_PRINTCLIENT:
        if (impl->bits && (lParam & PRF_CLIENT))
            BitBlt(reinterpret_cast<HDC>(wParam), 0, 0, impl->width_, impl->height_,
                   impl->bitmapDC, 0, 0, SRCCOPY);
        return 0;
    case WM_NCHITTEST:
        return impl->HitTest(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}) ? HTCLIENT : HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
    case WM_RBUTTONUP:
        {
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            POINT screenPoint = point;
            ClientToScreen(hwnd, &screenPoint);
            if (impl->HitTest(screenPoint) && impl->contextMenu)
            {
                impl->contextMenu(screenPoint);
            }
            return 0;
        }
    case WM_ERASEBKGND:
        return 1;
    case kFrameMessage:
        if (impl->scheduler.ConsumeMessage(wParam, lParam))
            impl->RenderFrame();
        return 0;
    case WM_DPICHANGED:
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
        impl->PlaceOnMonitor();
        if (impl->renderer)
            impl->ResizeTargets();
        return 0;
    case WM_DESTROY:
        impl->scheduler.Bind(nullptr, 0);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        impl->window = nullptr;
        impl->ReleaseGraphics();
        return 0;
    default:
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}
} // namespace LiveSDHost
