#pragma once

#include <windows.h>

#include <functional>
#include <memory>
#include <string>

namespace LiveSDHost
{
struct Live2DPlacement
{
    int x = 0;
    int y = 0;
    int width = 1;
    int height = 1;
};

Live2DPlacement CalculateLive2DPlacement(const RECT &workArea, UINT dpiX, UINT dpiY);

class Live2DOverlay
{
  public:
    using ContextMenuHandler = std::function<void(POINT)>;

    Live2DOverlay();
    ~Live2DOverlay();

    bool Open(const std::wstring &modelPath, ContextMenuHandler contextMenu);
    void Close();
    bool IsOpen() const;
    void Render();
    HWND GetWindow() const;

  private:
    struct Impl;
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    std::unique_ptr<Impl> impl_;
};
} // namespace LiveSDHost
