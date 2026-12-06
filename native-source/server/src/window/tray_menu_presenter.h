#pragma once

#include <memory>
#include <optional>
#include <windows.h>

class TrayMenuPresenter
{
  public:
    static TrayMenuPresenter &Instance();

    bool Bind(HWND hwnd);
    bool IsBound() const;
    bool IsOpenToUser() const;
    void Show(std::optional<POINT> liveSDAnchor);
    bool IsLiveSDMenuOpen() const;
    void Refresh();
    void Hide();
    void Present();
    void SyncFloatingToolbarToggle();
    void ApplyTheme();
    bool HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

  private:
    TrayMenuPresenter();
    ~TrayMenuPresenter();
    TrayMenuPresenter(const TrayMenuPresenter &) = delete;
    TrayMenuPresenter &operator=(const TrayMenuPresenter &) = delete;

    void RebuildScene();
    void AddLangBarItems();
    void PlaceAndShow(float widthDip, float heightDip);
    void OpenSchemeSubmenu();
    void CloseSchemeSubmenu();
    bool ExpandHostForSubmenu();
    void RestoreHostAfterSubmenu();

    struct Impl;
    std::unique_ptr<Impl> impl_;
    HWND hwnd_ = nullptr;
    bool bound_ = false;
    bool openToUser_ = false;
    std::optional<POINT> liveSDAnchor_;
};
