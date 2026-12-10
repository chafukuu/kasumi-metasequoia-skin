#include "window/candidate_presenter.h"

#include "config/ime_config.h"
#include "defines/defines.h"
#include "defines/globals.h"
#include "global/globals.h"
#include "ipc/candidate_translation_policy.h"
#include "ipc/event_listener.h"
#include "ipc/ipc.h"
#include "log/candidate_diag_log.h"
#include "skin/candidate_skin_catalog.h"
#include "window/candidate_animation_scheduler.h"
#include "window/candidate_skin_layers.h"
#include "window/candidate_skin_overlay.h"
#include "window/livesd_host.h"
#include "window/candidate_typing_star_events.h"
#include "utils/common_utils.h"
#include "utils/ime_utils.h"
#include "utils/window_utils.h"
#include "window/small_windows.h"
#include "window/candidate_skin_palette.h"
#include "window/candidate_skin_scene.h"
#include "window/candidate_skin_tokens.h"
#include "window/candidate_wheel_paging.h"
#include "window/ime_windows.h"

#include "msimeui/Controls.h"
#include "msimeui/DeviceResources.h"
#include "msimeui/Layout.h"
#include "msimeui/Scene.h"
#include "msimeui/Theme.h"
#include "msimeui/Window.h"

#include "engine/common/helpcode_utils.h"
#include "engine/core/scheme_type.h"
#include "engine/core/word_item.h"

#include <d2d1.h>
#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace
{
D2D1_COLOR_F ColorFromRgb(UINT rgb, float alpha = 1.0f)
{
    return CandidateColorFromRgb(rgb, alpha);
}

D2D1_COLOR_F ParseCssColor(const std::string &text, D2D1_COLOR_F fallback)
{
    return ParseCandidateCssColor(text, fallback);
}

int AlignHostPixels(int value)
{
    constexpr int kBucket = 64;
    if (value < 1)
    {
        value = 1;
    }
    return ((value + kBucket - 1) / kBucket) * kBucket;
}

// Recompute half-screen DIP limits against `scale` when it differs from the
// monitor-derived scale, so clamping and window sizing stay on one scale.
// 横排强制单行时宽度上限放开到整个屏幕宽度，横排列表只在超出屏幕时才换行。
HalfScreenDipLimits ApplyScaleToHalfScreenLimits(POINT pt, FLOAT scale)
{
    HalfScreenDipLimits limits = QueryHalfScreenDipLimitsForPoint(pt);
    const double widthFraction =
        GetConfiguredCandidateWindowSingleLine() && GetConfiguredCandidateWindowLayout() == "horizontal" ? 1.0 : 0.5;
    const double monitorWidthPx = static_cast<double>((std::max)(1, limits.monitor.right - limits.monitor.left));
    if (scale > 0.0f)
    {
        const double monitorHeightPx = static_cast<double>((std::max)(1, limits.monitor.bottom - limits.monitor.top));
        limits.scale = scale;
        limits.maxHeightDip = (monitorHeightPx * 0.5) / static_cast<double>(scale);
    }
    limits.maxWidthDip = (monitorWidthPx * widthFraction) / static_cast<double>(limits.scale);
    return limits;
}

std::wstring AssetRoot()
{
    return CommonUtils::get_ime_data_path_w();
}

constexpr float kShadowPadLeft = 32.0f;
constexpr float kShadowPadTop = 20.0f;
constexpr float kShadowPadRight = 32.0f;
constexpr float kShadowPadBottom = 40.0f;
// Below this fraction of the kept extent, the page really got smaller (fewer or
// shorter candidates) and the card follows it; above it, the difference is a
// late addition coming or going and the card keeps its size.
constexpr float kStickyCardShrinkRatio = 0.7f;

float StickyCardExtent(float kept, float natural)
{
    return natural >= kept || natural < kept * kStickyCardShrinkRatio ? natural : kept;
}

// 候选窗 HWND 上的动图帧定时器。宿主自己的定时器编号见 ime_windows_internal.h（2–14），这里避开它们。
constexpr UINT_PTR kCandidateAnimationTimerId = 0x0A11;
constexpr UINT kCandidateAnimationFrameMessage = WM_APP + 0x3A1;

// 系统「显示动画」关闭（设置 → 辅助功能 → 视觉效果 → 动画效果）时只显示动图首帧，与浏览器的
// prefers-reduced-motion 同一个开关。读不到时按开启处理。
bool SystemAnimationsEnabled()
{
    BOOL enabled = TRUE;
    if (!SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0))
    {
        return true;
    }
    return enabled != FALSE;
}

// 系统「透明效果」（设置 → 个性化 → 颜色）。关掉时系统材质一律退回纯色，皮肤的亚克力也跟着退回不透明底色。
// 读不到时按开启处理。
bool SystemTransparencyEnabled()
{
    DWORD value = 1;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"EnableTransparency", RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
    {
        return true;
    }
    return value != 0;
}

} // namespace

struct CandidatePresenter::Impl
{
    ~Impl()
    {
        if (visualHost)
        {
            resources.DiscardTarget();
            DestroyWindow(visualHost);
        }
    }

    msimeui::DeviceResources resources;
    std::unique_ptr<msimeui::Window> window;
    HWND visualHost = nullptr;
    std::optional<bool> candidateCloaked;
    std::optional<bool> visualCloaked;
    bool parked = false;
    bool settingInputRegion = false;
    std::optional<std::vector<RECT>> inputRegionRects;
    // 整棵候选框场景与套皮肤的逻辑（与设置页的皮肤预览共用）。下面几个是它里面的控件，候选窗要直接摆弄；
    // 场景结构（排列方式、翻页箭头、卷轴展开）变了它们就换成新建的那一批（见 RebuildScene）。
    CandidateSkinScene scene;
    std::shared_ptr<msimeui::StackPanel> root;
    std::shared_ptr<msimeui::Card> card;
    std::shared_ptr<msimeui::TextBlock> preedit;
    std::shared_ptr<msimeui::CandidateList> list;
    // 皮肤关掉翻页箭头时为空。
    std::shared_ptr<msimeui::PagerArrows> pager;
    // 卷轴展开皮肤（横排）才有这几样，其余皮肤为空。开了展开就不放翻页箭头。
    std::shared_ptr<CandidateExpandToggle> expandToggle;
    std::shared_ptr<msimeui::CandidateList> expandGrid;
    std::shared_ptr<CandidateExpandContent> expandContent;
    std::shared_ptr<msimeui::ScrollViewer> expandScroller;
    std::shared_ptr<CandidateExpandBody> expandBody;
    std::shared_ptr<msimeui::Popup> contextMenu;
    std::shared_ptr<msimeui::Popup> contextSubmenu;
    std::shared_ptr<msimeui::MenuFlyoutItem> fixPositionItem;
    D2D1_COLOR_F menuFill = D2D1::ColorF(0x2D2D2D);
    D2D1_COLOR_F menuBorder = ParseCssColor("#9b9b9b2e", D2D1::ColorF(0x3A3A3A, 0.18f));
    D2D1_COLOR_F menuText = D2D1::ColorF(0xE9E8E8);
    D2D1_COLOR_F menuHover = D2D1::ColorF(0x414141);
    RECT hostRectBeforeMenu{};
    bool contextMenuOpen = false;
    bool contextSubmenuOpen = false;
    bool hostExpandedForMenu = false;
    size_t contextMenuPageIndex = 0;
    std::optional<std::uint64_t> typingStarEpoch;
    CandidateAnimationScheduler animationScheduler;
};

CandidatePresenter::CandidatePresenter() = default;

CandidatePresenter &CandidatePresenter::Instance()
{
    static CandidatePresenter instance;
    return instance;
}

bool CandidatePresenter::IsBound() const
{
    return bound_;
}

bool CandidatePresenter::Bind(HWND hwnd)
{
    StopAnimationFrames();
    bound_ = false;
    animationClockRunning_ = false;
    hwnd_ = hwnd;
    if (!hwnd)
    {
        bound_ = false;
        impl_.reset();
        return false;
    }
    impl_ = std::make_unique<Impl>();
    // 场景里的点击都投递回候选窗的窗口过程，由宿主转给工作线程，不在鼠标分发途中改动状态。
    CandidateSkinScene::Callbacks callbacks;
    callbacks.itemActivated = [this](size_t index) { CommitItem(index); };
    callbacks.itemContextMenu = [this](size_t index, const POINT &clientPoint) {
        ShowItemContextMenu(index, clientPoint);
    };
    callbacks.pageArrow = [this](bool next) {
        if (hwnd_)
        {
            PostMessageW(hwnd_, WM_PAGE_CANDIDATE_ARROW, next ? CANDIDATE_PAGE_NEXT : CANDIDATE_PAGE_PREVIOUS, 1);
        }
    };
    callbacks.expandToggle = [this]() {
        if (hwnd_)
        {
            PostMessageW(hwnd_, WM_TOGGLE_CANDIDATE_EXPAND, 0, 0);
        }
    };
    callbacks.gridItemActivated = [this](size_t index) { CommitExpandedItem(index); };
    impl_->scene = CandidateSkinScene(std::move(callbacks));
    impl_->window = std::make_unique<msimeui::Window>(L"metasequoiaime_windows", L"cand", 1, 1);
    impl_->window->AdoptExistingHwnd(hwnd);
    impl_->window->SetStealFocusOnClick(false);
    impl_->animationScheduler.Bind(hwnd, kCandidateAnimationFrameMessage);
    // 先按当前皮肤搭好场景，第一次显示之前窗口就有内容可画。
    ApplySkin();
    bound_ = impl_->resources.EnsureForComposition(RenderHost());
    CAND_DIAG_LOGF(L"candidate-d2d bind hwnd={:#x} composition={}", reinterpret_cast<uintptr_t>(hwnd), bound_ ? 1 : 0);
    return bound_;
}

void CandidatePresenter::RebuildScene()
{
    if (!impl_ || !impl_->window || !impl_->scene.Root())
    {
        return;
    }
    // 场景由 CandidateSkinScene 搭（设置页的皮肤预览用的是同一份），这里只留下候选窗要直接摆弄的控件。
    impl_->root = impl_->scene.Root();
    impl_->card = impl_->scene.CardVisual();
    impl_->preedit = impl_->scene.Preedit();
    impl_->list = impl_->scene.List();
    impl_->pager = impl_->scene.Pager();
    impl_->expandToggle = impl_->scene.ExpandToggle();
    impl_->expandGrid = impl_->scene.ExpandGrid();
    impl_->expandContent = impl_->scene.ExpandContent();
    impl_->expandScroller = impl_->scene.ExpandScroller();
    impl_->expandBody = impl_->scene.ExpandBody();
    auto scene = std::make_unique<msimeui::Scene>();
    scene->SetRoot(impl_->root);
    impl_->window->SetScene(std::move(scene));
}

void CandidatePresenter::ApplySkin()
{
    if (!impl_ || !impl_->window)
    {
        return;
    }
    const std::string skinId = GetConfiguredCandidateSkin();
    // Resolve the effective light/dark mode before the cache check: with
    // theme_cand = "follow" the raw setting is unchanged when theme_mode or
    // the Windows theme flips, but the resolved colors are what we render
    // with, so the resolved mode must participate in the fingerprint.
    const bool candLight = ResolveConfiguredTheme(GetConfiguredThemeCand()) == "light";
    std::ostringstream fingerprint;
    fingerprint << skinId << '|' << GetConfiguredThemeCand() << '|' << (candLight ? 'L' : 'D') << '|'
                << GetConfiguredCandidateFont() << '|' << GetConfiguredCandidateFontSize() << '|'
                << GetConfiguredCandidateWindowPreeditFontSize() << '|' << GetConfiguredCandidateWindowLayout() << '|'
                << GetConfiguredCandidateTextColor() << '|' << GetConfiguredCandidateWindowPreeditStyle();
    fingerprint << '|' << GetConfiguredCandidateEnglishFont() << '|' << GetConfiguredCandidateWindowFitContent();
    // 卷轴展开网格的列数上限跟每页候选数走。
    fingerprint << '|' << GetConfiguredCandidatePageSize();
    // 同一个外部皮肤的 skin.toml 或图片改了，只有强制重载能看出来；带上重载代数让 D2D 也重读 manifest。
    fingerprint << '|' << GetCandidateSkinReloadRevision();
    // 亚克力皮肤在透明效果开关切换后要换底色和合成方式。
    fingerprint << '|' << (SystemTransparencyEnabled() ? 'T' : 't') << (backdropUnavailable_ ? 'U' : 'u');
    for (const auto &font : GetConfiguredCandidateFallbackFonts())
        fingerprint << '|' << font.size() << ':' << font;
    const std::string skinKey = fingerprint.str();
    if (skinKey == lastSkinFingerprint_ && impl_->card)
    {
        return;
    }
    lastSkinFingerprint_ = skinKey;
    // 换了皮肤：旧皮肤的动图不再续帧，新皮肤的动画从这一次显示重新起算。强制重载（重载代数变了）
    // 也走到这里，丢掉已解码的图片，皮肤目录里换过的图才会重新读取。
    StopAnimationFrames();
    animationClockRunning_ = false;
    impl_->scene.ResetTypedStars();
    impl_->resources.ClearImageCaches();

    CandidateSkinScene::Settings settings;
    settings.skinsRoot = std::filesystem::path(AssetRoot()) / L"skins";
    settings.skinId = skinId;
    settings.light = candLight;
    settings.horizontal = GetConfiguredCandidateWindowLayout() == "horizontal";
    settings.fontSize = static_cast<float>((std::max)(12, GetConfiguredCandidateFontSize()));
    settings.preeditFontSize = static_cast<float>((std::max)(12, GetConfiguredCandidateWindowPreeditFontSize()));
    settings.fontFamily = string_to_wstring(ResolveSystemFontFamilyForCss(GetConfiguredCandidateEnglishFont()));
    settings.resolveFontFamily = [](const std::string &family) {
        return string_to_wstring(ResolveSystemFontFamilyForCss(family));
    };
    for (const auto &font : GetConfiguredCandidateFallbackFontFamilies())
        settings.fallbackFontFamilies.push_back(string_to_wstring(font));
    settings.textColor = GetConfiguredCandidateTextColor();
    settings.preeditHidden = GetConfiguredCandidateWindowPreeditStyle() == "empty";
    settings.fitContent = GetConfiguredCandidateWindowFitContent();
    settings.pageSize = GetConfiguredCandidatePageSize();
    settings.framePadding = {kShadowPadLeft, kShadowPadTop, kShadowPadRight, kShadowPadBottom};
    settings.backdropAvailable = !backdropUnavailable_ && SystemTransparencyEnabled();
    const CandidateSkinScene::Result result = impl_->scene.Apply(settings);
    if (result.rebuilt)
    {
        // 旧场景的展开面板随场景一起丢掉，界面与工作线程都回到收起状态。
        SetExpanded(false);
        RebuildScene();
        lastSkinFingerprint_ = skinKey;
    }
    const CandSkinTokens &tokens = result.tokens;
    expandRows_ = result.expandRows;
    expandRowStepDip_ = result.expandRowStepDip;
    fitContent_ = result.fitContent;
    cardMinWidthDip_ = result.cardMinWidthDip;
    cardMaxWidthDip_ = result.cardMaxWidthDip;
    reserveMaxWidth_ = result.reserveMaxWidth;
    reservedLeft_.Reset();
    skinAnimates_ = result.skinAnimates;
    backdropActive_ = result.backdropActive;
    backdropRadiusDip_ = tokens.radius;
    if (backdropActive_)
    {
        impl_->resources.SetBackdropMaterial(result.backdropMaterial);
    }
    impl_->resources.SetBackdropComposition(backdropActive_);
    SetBandClickThrough(result.hasBandArtwork && !backdropActive_);
    impl_->menuFill = tokens.menuFill;
    impl_->menuBorder = tokens.menuBorder;
    impl_->menuText = tokens.menuText;
    impl_->menuHover = tokens.menuHover;

    msimeui::Theme theme = msimeui::ThemeManager::GetCurrent();
    theme.textInputFontFamily = string_to_wstring(GetConfiguredCandidateFont());
    if (theme.textInputFontFamily.empty())
    {
        theme.textInputFontFamily = L"Microsoft YaHei UI";
    }
    theme.uiFontFamily = theme.textInputFontFamily;
    theme.surface = tokens.surface;
    theme.border = tokens.border;
    theme.textPrimary = result.palette.text;
    theme.textSecondary = tokens.number;
    theme.primary = tokens.accent;
    theme.windowBackground = D2D1::ColorF(0, 0.0f);
    msimeui::ThemeManager::SetCurrent(theme);
}

void CandidatePresenter::SetBandClickThrough(bool enabled)
{
    if (enabled == (impl_->visualHost != nullptr))
        return;

    if (!enabled)
    {
        impl_->resources.DiscardTarget();
        DestroyWindow(impl_->visualHost);
        impl_->visualHost = nullptr;
        impl_->visualCloaked.reset();
        impl_->inputRegionRects.reset();
        SetWindowRgn(hwnd_, nullptr, FALSE);
        return;
    }

    // An HWND region clips both drawing and input. Put the composition on an
    // owned, mouse-transparent popup so the input HWND can keep a tight region.
    constexpr DWORD style =
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    HWND visualHost = CreateWindowExW(style, L"STATIC", L"cand-visual", WS_POPUP, 0, 0, 1, 1, hwnd_, nullptr,
                                      GetModuleHandleW(nullptr), nullptr);
    if (!visualHost)
        return;
    if (!SetLayeredWindowAttributes(visualHost, 0, 255, LWA_ALPHA))
    {
        DestroyWindow(visualHost);
        return;
    }
    impl_->visualHost = visualHost;
    SyncVisualHost();
    impl_->resources.DiscardTarget();
    if (!impl_->resources.EnsureForComposition(visualHost))
    {
        SetBandClickThrough(false);
    }
}

HWND CandidatePresenter::RenderHost() const
{
    return impl_->visualHost ? impl_->visualHost : hwnd_;
}

void CandidatePresenter::SyncVisualHost()
{
    if (!impl_->visualHost)
        return;
    RECT owner{};
    RECT visual{};
    if (GetWindowRect(hwnd_, &owner) && GetWindowRect(impl_->visualHost, &visual) && !EqualRect(&owner, &visual))
    {
        SetWindowPos(impl_->visualHost, nullptr, owner.left, owner.top, owner.right - owner.left,
                     owner.bottom - owner.top, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
    }
}

void CandidatePresenter::SetHostsCloaked(bool cloaked)
{
    if (!impl_)
    {
        SetCandidateHostCloaked(cloaked);
        return;
    }
    if (impl_->candidateCloaked != cloaked && SetCandidateHostCloaked(cloaked))
        impl_->candidateCloaked = cloaked;
    if (!impl_->visualHost || impl_->visualCloaked == cloaked)
        return;

    const BOOL value = cloaked ? TRUE : FALSE;
    if (SUCCEEDED(DwmSetWindowAttribute(impl_->visualHost, DWMWA_CLOAK, &value, sizeof(value))))
        impl_->visualCloaked = cloaked;
    if (!cloaked && !IsWindowVisible(impl_->visualHost))
    {
        ShowWindow(impl_->visualHost, SW_SHOWNOACTIVATE);
    }
}

void CandidatePresenter::UpdateInputRegion(const RECT &client, float dpi)
{
    if (!impl_->visualHost)
        return;

    std::vector<RECT> rects;
    const auto addBounds = [&](const msimeui::RectF &bounds) {
        const RECT pixels = msimeui::ToRectPixels(bounds, dpi);
        RECT hit{};
        if (!IntersectRect(&hit, &pixels, &client))
            return;
        // Consecutive candidates can share a row with no space between them.
        // Their internal edges can move without changing the native hit region.
        if (!rects.empty() && rects.back().top == hit.top && rects.back().bottom == hit.bottom &&
            rects.back().right == hit.left)
            rects.back().right = hit.right;
        else
            rects.push_back(hit);
    };
    if (impl_->list)
    {
        for (size_t i = 0; impl_->list->GetItem(i); ++i)
            addBounds(impl_->list->GetItemBounds(i));
    }
    if (impl_->pager)
        addBounds(impl_->pager->GetBounds());
    if (impl_->expandToggle)
        addBounds(impl_->expandToggle->GetBounds());
    if (expanded_ && impl_->expandScroller)
        addBounds(impl_->expandScroller->GetBounds());
    if (impl_->contextMenuOpen)
        addBounds(impl_->contextMenu->GetBounds());
    if (impl_->contextSubmenuOpen)
        addBounds(impl_->contextSubmenu->GetBounds());

    auto &previous = impl_->inputRegionRects;
    if (previous && std::equal(rects.begin(), rects.end(), previous->begin(), previous->end(),
                               [](const RECT &a, const RECT &b) { return EqualRect(&a, &b); }))
        return;

    HRGN region = CreateRectRgn(0, 0, 0, 0);
    HRGN part = CreateRectRgn(0, 0, 0, 0);
    bool ready = region && part;
    for (const RECT &rect : rects)
    {
        if (!ready || !SetRectRgn(part, rect.left, rect.top, rect.right, rect.bottom) ||
            CombineRgn(region, region, part, RGN_OR) == ERROR)
        {
            ready = false;
            break;
        }
    }
    if (part)
        DeleteObject(part);
    if (ready)
    {
        // Suppress the derived move/size notifications. Changing the hit shape
        // does not resize either HWND or require another frame.
        impl_->settingInputRegion = true;
        const bool applied = SetWindowRgn(hwnd_, region, FALSE) != 0;
        impl_->settingInputRegion = false;
        if (applied)
        {
            previous = std::move(rects);
            return;
        }
    }
    if (region)
    {
        DeleteObject(region);
    }
}

std::uint64_t CandidatePresenter::FillItemsFromUi()
{
    const Global::CandidatePageSnapshotPtr page = Global::LoadCandidatePageSnapshot();
    const bool translationsEnabled = GetConfiguredCandidateTranslationsEnabled();
    std::vector<msimeui::CandidateList::Item> items;
    items.reserve(page->page_views.size());
    for (size_t i = 0; i < page->page_views.size(); ++i)
    {
        const auto &view = page->page_views[i];
        msimeui::CandidateList::Item item;
        item.label = std::to_wstring(i + 1);
        item.text = string_to_wstring(view.text + view.badge);
        item.annotation = string_to_wstring(view.annotation);
        if (translationsEnabled)
        {
            // 逐段转成 UTF-16 再拼起来，区间按拼出来的串计。
            for (const auto &segment : FanyImeIpc::SegmentTranslationGloss(view.translation))
            {
                const std::wstring text = string_to_wstring(segment.text);
                if (segment.kind != FanyImeIpc::TranslationSegmentKind::Text)
                {
                    item.translationRuns.push_back({static_cast<UINT32>(item.translation.size()),
                                                    static_cast<UINT32>(text.size()),
                                                    segment.kind == FanyImeIpc::TranslationSegmentKind::Separator
                                                        ? msimeui::CandidateList::TextRunRole::Delimiter
                                                        : msimeui::CandidateList::TextRunRole::Secondary});
                }
                item.translation += text;
            }
        }
        items.push_back(std::move(item));
    }
    ignoreSelectionCallback_ = true;
    impl_->list->SetItems(std::move(items));
    impl_->list->SetSelectedIndex(static_cast<size_t>((std::max)(0, page->selected_index_in_page)));
    ignoreSelectionCallback_ = false;
    if (impl_->pager)
    {
        impl_->pager->SetEnabled(page->has_previous_page, page->has_next_page);
    }
    if (impl_->expandBody)
    {
        std::vector<msimeui::CandidateList::Item> gridItems;
        if (expanded_)
        {
            // 换了一批后续候选（新的一页或别的输入）就回到顶部；只是往后追加了候选则保持滚动位置。
            const bool sameContent = page->expanded_start == expandedStart_ && !expandedWords_.empty() &&
                                     !page->expanded_words.empty() &&
                                     page->expanded_words.front() == expandedWords_.front();
            if (!sameContent)
            {
                impl_->expandScroller->SetScrollOffset(0.0f);
                // 新的一批还没请求过「再展开」。
                expandRequestedCount_ = static_cast<size_t>(-1);
            }
            expandedStart_ = page->expanded_start;
            expandedWords_ = page->expanded_words;
            gridItems.reserve(expandedWords_.size());
            for (const auto &word : expandedWords_)
            {
                msimeui::CandidateList::Item item;
                item.text = word;
                gridItems.push_back(std::move(item));
            }
        }
        const bool showGrid = !gridItems.empty();
        impl_->expandGrid->SetItems(std::move(gridItems));
        impl_->expandContent->SetShowGrid(showGrid);
        impl_->expandToggle->SetExpanded(expanded_);
    }
    return page->generation;
}

void CandidatePresenter::CommitItem(size_t pageIndex)
{
    if (!hwnd_)
    {
        return;
    }
    PostMessageW(hwnd_, WM_COMMIT_CANDIDATE, static_cast<WPARAM>(pageIndex + 1), 0);
}

void CandidatePresenter::CommitExpandedItem(size_t gridIndex)
{
    if (!hwnd_ || gridIndex >= expandedWords_.size())
    {
        return;
    }
    // 文字随消息交给宿主窗口过程，由它释放。
    auto *text = new (std::nothrow) std::wstring(expandedWords_[gridIndex]);
    if (text && !PostMessageW(hwnd_, WM_COMMIT_CANDIDATE_AT,
                              static_cast<WPARAM>(static_cast<size_t>(expandedStart_) + gridIndex),
                              reinterpret_cast<LPARAM>(text)))
    {
        delete text;
    }
}

void CandidatePresenter::SetExpanded(bool expanded)
{
    expanded_ = expanded;
    Global::candidate_expand_panel_open.store(expanded, std::memory_order_release);
    if (!expanded)
    {
        expandedWords_.clear();
        expandedStart_ = 0;
        expandRequestedCount_ = 0;
    }
    if (!impl_ || !impl_->expandBody)
    {
        return;
    }
    impl_->expandToggle->SetExpanded(expanded);
    if (!expanded)
    {
        impl_->expandGrid->SetItems({});
        impl_->expandContent->SetShowGrid(false);
        impl_->expandScroller->SetScrollOffset(0.0f);
    }
}

void CandidatePresenter::ToggleExpanded()
{
    if (!impl_ || !impl_->expandBody || !::is_global_wnd_cand_shown)
    {
        return;
    }
    if (expanded_)
    {
        SetExpanded(false);
    }
    else
    {
        SetExpanded(true);
        // 后续候选由工作线程展开一批后随候选页一起发布过来，再刷新一次界面。
        expandRequestedCount_ = static_cast<size_t>(-1);
        PostMessageW(hwnd_, WM_EXPAND_CANDIDATES, 0, 0);
    }
    ShowFromGlobalState();
}

void CandidatePresenter::RequestMoreExpandedIfNearEnd()
{
    if (!expanded_ || !impl_ || !impl_->expandScroller || !hwnd_)
    {
        return;
    }
    // 滚到最后一行附近、且这一批候选还没请求过时，再要一批；工作线程展开不出新的就不会变，也就不再请求。
    const float remaining = impl_->expandScroller->GetMaxScrollOffset() - impl_->expandScroller->GetScrollOffset();
    if (remaining > expandRowStepDip_ * 1.5f || expandedWords_.size() == expandRequestedCount_)
    {
        return;
    }
    expandRequestedCount_ = expandedWords_.size();
    PostMessageW(hwnd_, WM_EXPAND_CANDIDATES, 0, 0);
}

void CandidatePresenter::ScrollExpanded(short delta)
{
    if (!expanded_ || !impl_ || !impl_->expandScroller)
    {
        return;
    }
    // 首行与网格一起滚，一格滚一行；高精度滚轮按比例滚。滚到顶或底就停住，展开与收起只认按钮。
    const float offset = impl_->expandScroller->GetScrollOffset();
    impl_->expandScroller->SetScrollOffset(offset - static_cast<float>(delta) / static_cast<float>(WHEEL_DELTA) *
                                                        expandRowStepDip_);
    RequestMoreExpandedIfNearEnd();
    InvalidateRect(hwnd_, nullptr, FALSE);
    UpdateWindow(hwnd_);
}

namespace
{
constexpr float kContextMenuWidthDip = 108.0f;
constexpr float kContextSubmenuWidthDip = 96.0f;

void StyleContextPopup(msimeui::Popup &popup, const D2D1_COLOR_F &fill, const D2D1_COLOR_F &border, float width)
{
    popup.SetMatchAnchorWidth(false);
    popup.SetWidth(width);
    popup.SetPadding({2.0f, 2.0f, 2.0f, 2.0f});
    popup.SetBackgroundFill(fill);
    popup.SetBorderColor(border);
    popup.SetCornerRadius(6.0f);
    popup.SetShadowEnabled(true);
    popup.SetOffset(0.0f, 0.0f);
    popup.SetConstrainToViewport(true);
}
} // namespace

void CandidatePresenter::ShowItemContextMenu(size_t pageIndex, POINT clientPoint)
{
    if (!hwnd_ || !impl_ || !impl_->list || !impl_->window)
    {
        return;
    }

    CloseContextMenu(true);
    impl_->contextMenuPageIndex = pageIndex;

    // A mouse callback has no posted-message handoff at all, so it must not walk the worker's live page either.
    const Global::CandidatePageSnapshotPtr page = Global::LoadCandidatePageSnapshot();
    // 冻结的是用户右键时看见的那一页：已发布但还没画出来的一页不算。
    FanyNamedPipe::NoteCandidateUiInteraction(
        Global::rendered_candidate_page_generation.load(std::memory_order_acquire));
    std::wstring word;
    if (pageIndex < page->page_words.size())
    {
        word = page->page_words[pageIndex];
    }
    size_t codePoints = 0;
    for (size_t i = 0; i < word.size(); ++i)
    {
        ++codePoints;
        if (i + 1 < word.size() && IS_HIGH_SURROGATE(word[i]) && IS_LOW_SURROGATE(word[i + 1]))
        {
            ++i;
        }
    }
    const bool showDelete = codePoints != 1;
    const WPARAM oneBased = static_cast<WPARAM>(pageIndex + 1);

    auto makeItem = [this](const std::wstring &text, bool hasSubmenu, std::function<void()> onClick) {
        auto item = std::make_shared<msimeui::MenuFlyoutItem>(text, hasSubmenu);
        item->SetColors(impl_->menuText, impl_->menuHover);
        if (onClick)
        {
            item->SetOnClick(std::move(onClick));
        }
        return item;
    };

    auto stack = std::make_shared<msimeui::StackPanel>(0.0f);
    auto pin = makeItem(L"置顶", false, [this, oneBased]() {
        CloseContextMenu(true);
        PostMessageW(hwnd_, WM_PIN_TO_TOP_CANDIDATE, oneBased, 0);
    });
    pin->SetOnHover([this](bool hovered) {
        if (hovered)
        {
            CloseFixSubmenu();
        }
    });
    impl_->fixPositionItem = makeItem(L"固定排位", true, {});
    impl_->fixPositionItem->SetOnHover([this](bool hovered) {
        if (hovered)
        {
            OpenFixSubmenu();
        }
    });
    stack->AddChild(pin);
    stack->AddChild(impl_->fixPositionItem);
    if (showDelete)
    {
        auto del = makeItem(L"删除", false, [this, oneBased]() {
            CloseContextMenu(true);
            PostMessageW(hwnd_, WM_DELETE_CANDIDATE, oneBased, 0);
        });
        del->SetOnHover([this](bool hovered) {
            if (hovered)
            {
                CloseFixSubmenu();
            }
        });
        stack->AddChild(del);
    }

    auto subStack = std::make_shared<msimeui::StackPanel>(0.0f);
    for (int position = 1; position <= 5; ++position)
    {
        const std::wstring label = L"第 " + std::to_wstring(position) + L" 位";
        subStack->AddChild(makeItem(label, false, [this, oneBased, position]() {
            CloseContextMenu(true);
            PostMessageW(hwnd_, WM_FIX_CANDIDATE_POSITION, oneBased, position);
        }));
    }
    auto separator = std::make_shared<msimeui::MenuSeparator>();
    separator->SetColor(D2D1::ColorF(impl_->menuText.r, impl_->menuText.g, impl_->menuText.b, 0.125f));
    subStack->AddChild(separator);
    subStack->AddChild(makeItem(L"取消固定", false, [this, oneBased]() {
        CloseContextMenu(true);
        PostMessageW(hwnd_, WM_CLEAR_CANDIDATE_POSITION, oneBased, 0);
    }));

    impl_->contextMenu = std::make_shared<msimeui::Popup>(stack);
    StyleContextPopup(*impl_->contextMenu, impl_->menuFill, impl_->menuBorder, kContextMenuWidthDip);
    impl_->contextSubmenu = std::make_shared<msimeui::Popup>(subStack);
    StyleContextPopup(*impl_->contextSubmenu, impl_->menuFill, impl_->menuBorder, kContextSubmenuWidthDip);

    const msimeui::PointF anchor = impl_->window->ClientPixelsToDips(clientPoint);
    impl_->contextMenu->SetAnchorRect({anchor.x, anchor.y, 1.0f, 1.0f});
    ExpandHostForMenu(clientPoint);

    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->AddPopup(impl_->contextMenu, [this]() { CloseContextMenu(true); });
        impl_->contextMenuOpen = true;
    }
    Present();
}

void CandidatePresenter::CloseContextMenu(bool restoreHost)
{
    if (!impl_ || !impl_->window)
    {
        return;
    }

    // ShowFromGlobalState and Hide call this on every keystroke, so the hover
    // teardown and the repaint below only run when a menu is actually up.
    const bool hadPopup = impl_->contextMenu || impl_->contextSubmenu;
    if (hadPopup)
    {
        // Window caches the hovered and focused Visual as raw pointers. They
        // point into the popup destroyed a few lines below, so they have to be
        // dropped first or the next mouse message dispatches through a dangling
        // pointer.
        impl_->window->DispatchImportedMessage(WM_MOUSELEAVE, 0, 0);
        impl_->window->FocusVisual(nullptr);
    }

    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        if (impl_->contextSubmenu)
        {
            scene->RemovePopup(impl_->contextSubmenu.get(), false);
        }
        if (impl_->contextMenu)
        {
            scene->RemovePopup(impl_->contextMenu.get(), false);
        }
    }
    impl_->contextMenuOpen = false;
    impl_->contextSubmenuOpen = false;
    impl_->fixPositionItem.reset();
    impl_->contextMenu.reset();
    impl_->contextSubmenu.reset();
    if (restoreHost)
    {
        RestoreHostAfterMenu();
    }
    else
    {
        impl_->hostExpandedForMenu = false;
    }
    if (hadPopup)
    {
        Present();
    }
}

void CandidatePresenter::OpenFixSubmenu()
{
    if (!impl_ || !impl_->window || !impl_->contextSubmenu || !impl_->fixPositionItem || impl_->contextSubmenuOpen)
    {
        return;
    }
    const msimeui::RectF anchor = impl_->fixPositionItem->GetBounds();
    if (anchor.width < 1.0f || anchor.height < 1.0f)
    {
        return;
    }
    impl_->contextSubmenu->SetAnchorRect(anchor);
    impl_->contextSubmenu->SetOffset(anchor.width - 2.0f, -anchor.height);
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->AddPopup(impl_->contextSubmenu, [this]() { impl_->contextSubmenuOpen = false; });
        impl_->contextSubmenuOpen = true;
    }
}

void CandidatePresenter::CloseFixSubmenu()
{
    if (!impl_ || !impl_->window || !impl_->contextSubmenu || !impl_->contextSubmenuOpen)
    {
        return;
    }
    // The submenu visual outlives this call (contextSubmenu keeps it alive for
    // a later reopen), but it leaves the scene here, so the cached hover has to
    // go with it. Focus stays where it is: the parent menu is still open.
    impl_->window->DispatchImportedMessage(WM_MOUSELEAVE, 0, 0);
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        scene->RemovePopup(impl_->contextSubmenu.get(), false);
    }
    impl_->contextSubmenuOpen = false;
    Present();
}

void CandidatePresenter::ExpandHostForMenu(POINT clientPoint)
{
    if (!hwnd_ || !impl_ || !impl_->window)
    {
        return;
    }
    RECT windowRect{};
    RECT clientRect{};
    GetWindowRect(hwnd_, &windowRect);
    GetClientRect(hwnd_, &clientRect);
    if (!impl_->hostExpandedForMenu)
    {
        impl_->hostRectBeforeMenu = windowRect;
        impl_->hostExpandedForMenu = true;
    }

    const float dpi = impl_->window->GetDpi();
    const msimeui::PointF anchor = impl_->window->ClientPixelsToDips(clientPoint);
    const msimeui::SizeF clientDip = impl_->window->ClientPixelsToDips(SIZE{clientRect.right, clientRect.bottom});
    const float needWidth =
        (std::max)(clientDip.width, anchor.x + kContextMenuWidthDip + kContextSubmenuWidthDip + 16.0f);
    const float needHeight = (std::max)(clientDip.height, (std::max)(anchor.y + 168.0f, 176.0f));
    const int widthPx = (std::max)(static_cast<int>(windowRect.right - windowRect.left),
                                   static_cast<int>(std::ceil(needWidth * dpi / 96.0f)));
    const int heightPx = (std::max)(static_cast<int>(windowRect.bottom - windowRect.top),
                                    static_cast<int>(std::ceil(needHeight * dpi / 96.0f)));
    if (widthPx == windowRect.right - windowRect.left && heightPx == windowRect.bottom - windowRect.top)
    {
        return;
    }
    SetWindowPos(hwnd_, HWND_TOPMOST, windowRect.left, windowRect.top, widthPx, heightPx,
                 SWP_NOACTIVATE | SWP_NOZORDER);
}

void CandidatePresenter::RestoreHostAfterMenu()
{
    if (!hwnd_ || !impl_ || !impl_->hostExpandedForMenu)
    {
        return;
    }
    const RECT &rc = impl_->hostRectBeforeMenu;
    SetWindowPos(hwnd_, nullptr, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                 SWP_NOACTIVATE | SWP_NOZORDER);
    impl_->hostExpandedForMenu = false;
}

void CandidatePresenter::PlaceAndShow(POINT caret, float widthDip, float heightDip, float cardLeftDip, float cardTopDip,
                                      const ResolvedCandidateScale &resolved)
{
    FLOAT scale = resolved.scale;
    CandidateScaleSource scaleSource = resolved.source;
    if (scale <= 0.0f)
    {
        const ResolvedCandidateScale now = ResolveCandidateScaleForCaret(caret);
        scale = now.scale;
        scaleSource = now.source;
    }
    if (scale <= 0.0f)
    {
        scale = 1.0f;
        scaleSource = CandidateScaleSource::Monitor;
    }
    const HalfScreenDipLimits limits = ApplyScaleToHalfScreenLimits(caret, scale);
    widthDip = static_cast<float>(ClampWidthDipToHalfScreen(widthDip, limits));
    heightDip = static_cast<float>(ClampHeightDipToHalfScreen(heightDip, limits));
    lastLayoutWidthDip_ = widthDip;
    lastLayoutHeightDip_ = heightDip;
    cardLeftDip = (std::max)(0.0f, cardLeftDip);
    cardTopDip = (std::max)(0.0f, (std::min)(cardTopDip, heightDip));
    float cardWidthDip = (std::max)(widthDip - cardLeftDip - kShadowPadRight, 1.0f);
    float cardHeightDip = (std::max)(heightDip - cardTopDip - kShadowPadBottom, 1.0f);
    if (impl_->card)
    {
        const msimeui::RectF card = impl_->card->GetBounds();
        if (card.width > 1.0f)
        {
            cardWidthDip = card.width;
        }
        if (card.height > 1.0f)
        {
            cardHeightDip = card.height;
        }
    }
    auto properPos = std::make_shared<std::pair<int, int>>();
    // Position the opaque card, not the decoration or drop shadow around it.
    AdjustCandidateWindowPosition(&caret, {cardWidthDip, cardHeightDip}, properPos, scale, cardWidthDip);
    int widthPx = AlignHostPixels((std::max)(1, static_cast<int>(std::ceil(widthDip * scale))));
    int heightPx = AlignHostPixels((std::max)(1, static_cast<int>(std::ceil(heightDip * scale))));
    widthPx = (std::max)(widthPx, lastHostWidthPx_);
    heightPx = (std::max)(heightPx, lastHostHeightPx_);
    lastHostWidthPx_ = widthPx;
    lastHostHeightPx_ = heightPx;
    const int cardLeftPx = static_cast<int>(std::lround(cardLeftDip * scale));
    const int cardTopPx = static_cast<int>(std::lround(cardTopDip * scale));
    const int cardHeightPx = (std::max)(1, static_cast<int>(std::ceil(cardHeightDip * scale)));
    if (reserveMaxWidth_ && cardMaxWidthDip_ > 0.0f)
    {
        // Reserve transparent drawing capacity from the first show so card
        // growth can reuse the surface. The portrait itself follows the live
        // card edge in the scene, as does the card's hit region.
        const int artworkRightPx =
            AlignHostPixels(static_cast<int>(std::ceil((cardLeftDip + cardMaxWidthDip_ + kShadowPadRight) * scale)));
        widthPx = (std::max)(widthPx, artworkRightPx);
    }
    int x = properPos->first - cardLeftPx;
    int y = properPos->second - cardTopPx;
    const MonitorCoordinates monitor = GetMonitorCoordinatesFromPoint(caret);
    // Clamp the opaque card, not the host window — same rule the vertical branch
    // below already follows. The host carries transparent shadow padding, is
    // rounded up to a 64px bucket and only ever grows while typing, so clamping
    // *its* right edge shoved the card left by all of that slack. AdjustCandidate-
    // WindowPosition had already parked the card flush against the screen edge;
    // deleting a character kept the stale (larger) host width, so the card's left
    // edge froze and its right edge drifted further from the edge on every delete.
    const int cardWidthPx = (std::max)(1, static_cast<int>(std::ceil(cardWidthDip * scale)));
    const auto reserved = reserveMaxWidth_
                              ? reservedLeft_.Place(caret.x, {monitor.left, monitor.top, monitor.right, monitor.bottom},
                                                    scale, cardMaxWidthDip_)
                              : std::nullopt;
    if (reserved)
    {
        // A maximum-width card is positioned on the first usable frame. Only
        // use that reservation for X; rendering, host size and Y still use the
        // actual current card, preserving fit_content and above/below flipping.
        x = reserved->cardLeftPx - cardLeftPx;
        if (reserved->captured)
            CAND_DIAG_LOGF(L"candidate-position reserve-max-width captured card_left_px={} max_width_dip={:.3f} "
                           L"scale={:.3f} work=({},{})-({},{})",
                           reserved->cardLeftPx, cardMaxWidthDip_, scale, monitor.left, monitor.top, monitor.right,
                           monitor.bottom);
    }
    else
    {
        const int edgePadPx = static_cast<int>(std::lround(2.0f * scale));
        const int cardX = std::clamp(x + cardLeftPx, monitor.left + edgePadPx,
                                     (std::max)(monitor.left + edgePadPx, monitor.right - edgePadPx - cardWidthPx));
        x = cardX - cardLeftPx;
    }
    // Use the same DPI-scaled pad and upward rounding as the placement policy.
    // A fractional card height must not lose its last physical pixel at a seam.
    const int edgePadPx = static_cast<int>(std::lround(2.0f * scale));
    const int cardY = std::clamp(y + cardTopPx, monitor.top + edgePadPx,
                                 (std::max)(monitor.top + edgePadPx, monitor.bottom - edgePadPx - cardHeightPx));
    y = cardY - cardTopPx;
    // Rendering must use the same scale the window is sized with: the ui
    // override replaces GetDpiForWindow (144 inside RDP) so DIPs map exactly
    // onto the pixels computed above. Must land before EnsureForComposition —
    // a freshly created target reads it through DpiForHwnd() — and before the
    // resize below, whose WM_SIZE already presents.
    const FLOAT dpiOverride = scale * 96.0f;
    impl_->window->SetDpiOverride(dpiOverride);
    impl_->resources.SetDpiOverride(dpiOverride);
    // The card is clamped to the work area, but the host around it carries the
    // shadow padding and the 64px bucket slack, so near the right or bottom edge
    // it reached onto the neighbouring monitor. DWM applies a window move and a
    // swap-chain present independently and in no guaranteed order, so a frame
    // can pair either card with either host origin; whatever it put past the
    // card then flashed on the next screen. Cut the host at the work-area edge:
    // nothing can be drawn outside the caret's monitor, whatever DWM pairs up.
    // The card still fits (it was clamped above); only its shadow is trimmed.
    const int hostWidthPx = (std::max)(1, (std::min)(widthPx, monitor.right - x));
    const int hostHeightPx = (std::max)(1, (std::min)(heightPx, monitor.bottom - y));
    // Submission order still decides which stale pairing is likelier. Moving a
    // host left/up before the present, and right/down after it, keeps the
    // stale frame on the side of the card that is already on screen.
    RECT current{};
    DWORD cloaked = 0;
    const bool onScreen =
        IsWindowVisible(hwnd_) && GetWindowRect(hwnd_, &current) && current.top != Global::INVALID_Y &&
        SUCCEEDED(DwmGetWindowAttribute(hwnd_, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked == 0;
    const int firstX = onScreen && x > current.left ? current.left : x;
    const int firstY = onScreen && y > current.top ? current.top : y;
    // WM_SIZE from this resize would present the frame once more right before
    // the synchronous paint below; let it only resize the swap chain.
    impl_->parked = false;
    if (!onScreen || firstX != current.left || firstY != current.top || hostWidthPx != current.right - current.left ||
        hostHeightPx != current.bottom - current.top || !(GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST))
    {
        placingHost_ = true;
        SetWindowPos(hwnd_, HWND_TOPMOST, firstX, firstY, hostWidthPx, hostHeightPx, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        placingHost_ = false;
    }
    impl_->resources.EnsureForComposition(RenderHost());
    // Consume the setters' dirty region through BeginPaint once. A failed
    // frame or an invalidation raised while rendering must remain pending.
    if (impl_->visualHost)
    {
        // Even a candidate page without mouse targets still needs a paint.
        RedrawWindow(hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_INTERNALPAINT | RDW_UPDATENOW);
    }
    else
    {
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
    }
    if (firstX != x || firstY != y)
    {
        SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSIZE);
    }
    SetHostsCloaked(false);
    LiveSDHost::SetCandidateAnchor(
        {x + cardLeftPx, y + cardTopPx, x + cardLeftPx + cardWidthPx, y + cardTopPx + cardHeightPx}, scale);
    hasPlacementTrace_ = true;
    lastPlacementCaret_ = caret;
    lastPlacementFirst_ = {firstX, firstY};
    lastPlacementScale_.scale = scale;
    lastPlacementScale_.source = scaleSource;
    lastPlacementWasOnScreen_ = onScreen;
    TraceCurrentPlacement();
}

void CandidatePresenter::TraceCurrentPlacement()
{
    // Keep the diagnostic-off path allocation-free, including dedup shows.
    if (!DiagnosticLog::IsEnabled())
        return;
    if (!hasPlacementTrace_ || !impl_ || !impl_->card || !hwnd_ || lastPlacementScale_.scale <= 0.0f)
        return;
    RECT host{};
    if (!GetWindowRect(hwnd_, &host) || host.top == Global::INVALID_Y)
        return;
    const float scale = lastPlacementScale_.scale;
    const msimeui::RectF card = impl_->card->GetBounds();
    const int cardX = host.left + static_cast<int>(std::lround(card.x * scale));
    const int cardY = host.top + static_cast<int>(std::lround(card.y * scale));
    const int cardWidth = (std::max)(1, static_cast<int>(std::ceil(card.width * scale)));
    const MonitorCoordinates monitor = GetMonitorCoordinatesFromPoint(lastPlacementCaret_);
    const CandidateMainRowGeometry row = impl_->scene.MainRowGeometry();
    // All values are numeric geometry. No candidate text, label, preedit or
    // signature enters this trace. Arrays come from the layout just presented.
    CAND_DIAG_LOGF(
        L"candidate-d2d place source={} scale={:.3f} hwnd_dpi={} system_dpi={} remote={} caret=({},{}) "
        L"size_px=({},{}) host=({},{}) first=({},{}) on_screen={} card_px=({},{} {}w) monitor=({},{})-({},{}) "
        L"item_edges_dip={} item_range_dip={}",
        lastPlacementScale_.source == CandidateScaleSource::RdpForeground ? L"rdp-foreground" : L"monitor", scale,
        GetDpiForWindow(hwnd_), GetDpiForSystem(), GetSystemMetrics(SM_REMOTESESSION) ? 1 : 0, lastPlacementCaret_.x,
        lastPlacementCaret_.y, host.right - host.left, host.bottom - host.top, host.left, host.top,
        lastPlacementFirst_.x, lastPlacementFirst_.y, lastPlacementWasOnScreen_, cardX, cardY, cardWidth, monitor.left,
        monitor.top, monitor.right, monitor.bottom, CandidateGeometryDipArray(row.edgesDip),
        CandidateGeometryDipArray(row.rangeDip));
}

void CandidatePresenter::ShowFromGlobalState()
{
    ShowFromGlobalState(POINT{Global::Point[0], Global::Point[1]});
}

void CandidatePresenter::ShowFromGlobalState(POINT caret)
{
    if (!bound_ || !hwnd_ || !impl_ || !impl_->root)
    {
        return;
    }
    // A composition can start before the host reports a usable text extent
    // (first focus, or resuming after a long idle). The caret then arrives as
    // (0, INVALID_Y), which placement would clamp into the monitor's work area.
    // Hide even an already-visible host until a real anchor arrives. Preserve
    // the show request so MoveCandidate / the settle timer can place it later.
    if (caret.y == Global::INVALID_Y)
    {
        impl_->scene.ResetTypedStars();
        CloseContextMenu(false);
        StopAnimationFrames();
        SetHostsCloaked(true);
        ::is_global_wnd_cand_shown = true;
        Global::SetCandidateWindowRenderedVisible(true);
        CAND_DIAG_LOGF(L"candidate-d2d show deferred: no usable caret anchor ({},{})", caret.x, caret.y);
        return;
    }
    CloseContextMenu(false);
    ApplySkin();
    // 减少动画的系统开关可能随时改，每次显示都重读；v1 皮肤从不播放。动画从候选窗出现时起算，
    // 同一次显示里的按键不会让它重头开始。
    impl_->resources.SetAnimationsEnabled(skinAnimates_ && SystemAnimationsEnabled());
    if (!animationClockRunning_)
    {
        impl_->resources.SetAnimationEpoch(msimeui::DeviceResources::AnimationClock::now());
        animationClockRunning_ = true;
    }
    ConsumeTypedStarInput();
    std::wstring preedit;
    size_t caretIndex = 0;
    if (GetConfiguredCandidateWindowPreeditStyle() != "empty")
    {
        preedit = GetPreeditWithCaretMarker();
        const size_t marker = preedit.find(L'\uE000');
        if (marker != std::wstring::npos)
        {
            caretIndex = marker;
            preedit.erase(marker, 1);
        }
        else
        {
            caretIndex = preedit.size();
        }
    }
    impl_->preedit->SetText(preedit);
    if (preedit.empty() && GetConfiguredCandidateWindowPreeditStyle() == "empty")
    {
        impl_->preedit->ClearCaret();
        impl_->preedit->SetHeight(0.0f);
    }
    else
    {
        impl_->preedit->ClearHeight();
        impl_->preedit->SetCaretIndex(caretIndex);
    }
    const std::uint64_t renderedGeneration = FillItemsFromUi();
    impl_->list->SetHoverEnabled(hoverArmed_);
    if (impl_->pager)
    {
        impl_->pager->SetHoverEnabled(hoverArmed_);
    }
    if (impl_->expandBody)
    {
        impl_->expandGrid->SetHoverEnabled(hoverArmed_);
        impl_->expandToggle->SetHoverEnabled(hoverArmed_);
    }
    // Resolve the scale once per show and thread it through measure, clamping,
    // window sizing and rendering DPI — a foreground window changing mid-show
    // must not split measure (clamped at one scale) from placement (another).
    const ResolvedCandidateScale scale = ResolveCandidateScaleForCaret(caret);
    const HalfScreenDipLimits limits = ApplyScaleToHalfScreenLimits(caret, scale.scale);
    const float maxW = limits.maxWidthDip > 1.0 ? static_cast<float>(limits.maxWidthDip) : 480.0f;
    const float maxH = limits.maxHeightDip > 1.0 ? static_cast<float>(limits.maxHeightDip) : 640.0f;
    float widthDip = 0.0f;
    float heightDip = 0.0f;
    auto layoutRoot = [&]() {
        impl_->root->InvalidateMeasure();
        const msimeui::SizeF measured = impl_->root->MeasureInLayout({maxW, maxH});
        widthDip = (std::max)(measured.width, cardMinWidthDip_ + kShadowPadLeft + kShadowPadRight);
        heightDip = (std::max)(measured.height, 36.0f);
        impl_->root->InvalidateArrange();
        impl_->root->ArrangeInLayout({0.0f, 0.0f, widthDip, heightDip});
    };
    // Late additions to the page (translations, cloud/AI/English merges) change
    // the card's size between two frames of the same input, and the eye reads
    // that as flicker even though every frame is complete. For one input
    // (preedit + caret + page) the card therefore only grows; it shrinks back
    // only when the natural size falls well below the kept one (a page that
    // really got smaller). Another keystroke, caret move or page turn is a
    // different page and starts from its natural size, as does Hide();
    // carrying the old size over leaves blank rows at the bottom.
    if (impl_->card)
    {
        impl_->card->SetMinWidth(cardMinWidthDip_);
        impl_->card->ClearMinHeight();
    }
    layoutRoot();
    if (impl_->card)
    {
        std::wstring stickyKey = GetPreeditWithCaretMarker();
        stickyKey += L'#';
        stickyKey += std::to_wstring(Global::candidate_ui.page_index);
        // 展开与收起是两种尺寸，不能互相撑住。
        if (expanded_)
            stickyKey += L"#expanded";
        if (stickyKey != stickyCardKey_)
        {
            stickyCardKey_ = std::move(stickyKey);
            stickyCardWidthDip_ = 0.0f;
            stickyCardHeightDip_ = 0.0f;
        }
        const msimeui::RectF natural = impl_->card->GetBounds();
        float maxCardWidthDip = (std::max)(cardMinWidthDip_, maxW - kShadowPadLeft - kShadowPadRight);
        if (cardMaxWidthDip_ > 0.0f)
            maxCardWidthDip = (std::min)(maxCardWidthDip, cardMaxWidthDip_);
        // fit_content 的卡片严格跟随文字宽度，只保留高度的只增不减。
        stickyCardWidthDip_ = fitContent_
                                  ? natural.width
                                  : (std::min)(StickyCardExtent(stickyCardWidthDip_, natural.width), maxCardWidthDip);
        stickyCardHeightDip_ = StickyCardExtent(stickyCardHeightDip_, natural.height);
        if (stickyCardWidthDip_ > natural.width + 0.5f || stickyCardHeightDip_ > natural.height + 0.5f)
        {
            impl_->card->SetMinWidth((std::max)(cardMinWidthDip_, stickyCardWidthDip_));
            impl_->card->SetMinHeight(stickyCardHeightDip_);
            layoutRoot();
        }
    }
    hoverArmed_ = false;
    if (!GetCursorPos(&hoverBaseline_))
    {
        hoverBaseline_ = {};
    }
    float cardLeftDip = 0.0f;
    float cardTopDip = 0.0f;
    if (impl_->card)
    {
        const msimeui::RectF card = impl_->card->GetBounds();
        cardLeftDip = card.x;
        cardTopDip = card.y;
    }
    PlaceAndShow(caret, widthDip, heightDip, cardLeftDip, cardTopDip, scale);
    ::is_global_wnd_cand_shown = true;
    Global::SetCandidateWindowRenderedVisible(true);
    // 后续候选不够填满一屏时，不用等滚动就再要一批。
    RequestMoreExpandedIfNearEnd();
    // PlaceAndShow presented while the host was still being placed; it is placed and shown only now.
    ScheduleAnimationFrame();
    // PlaceAndShow paints synchronously, so the page is on screen now. Echo the generation of the
    // snapshot that was actually rendered (not the latest published one) so a pending digit/space
    // selection can settle against the same page the user is looking at.
    Global::PublishRenderedCandidatePageGeneration(renderedGeneration);
}

bool CandidatePresenter::ConsumeTypedStarInput()
{
    // Worker resets own input continuity. Delayed UI hides and shows only
    // consume finished pairs, so they cannot erase a new pending character.
    const auto typingEvents = CandidateTypingStars::ConsumeSnapshot();
    const bool epochChanged = impl_->typingStarEpoch && *impl_->typingStarEpoch != typingEvents.epoch;
    if (epochChanged)
        impl_->scene.ResetTypedStars();
    impl_->typingStarEpoch = typingEvents.epoch;
    if (impl_->resources.AreAnimationsEnabled())
    {
        const auto time = msimeui::DeviceResources::AnimationClock::now();
        impl_->scene.EmitTypedStarPairs(typingEvents.bursts, time);
        return typingEvents.bursts != 0 || epochChanged;
    }
    impl_->scene.ResetTypedStars();
    return epochChanged;
}

void CandidatePresenter::PresentTypedStarsFromInput()
{
    if (!bound_ || !hwnd_ || !impl_ || !impl_->window || !::is_global_wnd_cand_shown || !IsWindowVisible(hwnd_))
        return;
    const bool previouslyAnimated = impl_->resources.AreAnimationsEnabled();
    impl_->resources.SetAnimationsEnabled(skinAnimates_ && SystemAnimationsEnabled());
    const bool decorationChanged = ConsumeTypedStarInput();
    if (decorationChanged || (previouslyAnimated && !impl_->resources.AreAnimationsEnabled()))
    {
        // Paint through BeginPaint so SpawnPairs' dirty region is consumed once.
        // Render may invalidate again (e.g. smooth scrolling); preserve that work.
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
    }
}

void CandidatePresenter::Hide()
{
    LiveSDHost::ClearCandidateAnchor();
    if (!hwnd_)
    {
        return;
    }
    if (impl_)
    {
        impl_->scene.ResetTypedStars();
    }
    hasPlacementTrace_ = false;
    reservedLeft_.Reset();
    CloseContextMenu(false);
    StopAnimationFrames();
    animationClockRunning_ = false;
    ::is_global_wnd_cand_shown = false;
    Global::SetCandidateWindowRenderedVisible(false);
    hoverArmed_ = false;
    wheelDeltaAccumulator_ = 0;
    SetExpanded(false);
    if (impl_ && impl_->list)
    {
        impl_->list->SetHoverEnabled(false);
    }
    if (impl_ && impl_->pager)
    {
        impl_->pager->SetHoverEnabled(false);
    }
    if (impl_ && impl_->expandBody)
    {
        impl_->expandGrid->SetHoverEnabled(false);
        impl_->expandToggle->SetHoverEnabled(false);
    }
    // Cloaking keeps the swap chain's last frame. The next show presents and
    // then uncloaks, but DWM may compose the uncloaked host before it latches
    // that present: one frame of the previous card at the new origin. After a
    // wide card, a narrower one clamped to the right screen edge sits further
    // right, so the stale card spilled onto the next monitor. Leave nothing
    // behind to show.
    if (!impl_ || !impl_->parked)
    {
        PresentEmptyFrame();
        SetHostsCloaked(true);
        const bool parked = SetWindowPos(hwnd_, nullptr, 0, Global::INVALID_Y, 0, 0,
                                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW) != 0;
        if (impl_)
            impl_->parked = parked;
    }
    lastHostWidthPx_ = 0;
    lastHostHeightPx_ = 0;
    stickyCardKey_.clear();
    stickyCardWidthDip_ = 0.0f;
    stickyCardHeightDip_ = 0.0f;
}

bool CandidatePresenter::Present()
{
    if (!bound_ || !hwnd_ || !impl_ || !impl_->window)
    {
        return false;
    }
    if (impl_->parked)
        return true;
    RECT rc{};
    if (!GetClientRect(hwnd_, &rc))
        return false;
    const UINT width = static_cast<UINT>((std::max)(1L, rc.right));
    const UINT height = static_cast<UINT>((std::max)(1L, rc.bottom));
    if (!impl_->resources.EnsureForComposition(RenderHost()))
    {
        if (!impl_->resources.UsesBackdropComposition())
        {
            return false;
        }
        // 建不起 Windows.UI.Composition：本次运行退回交换链，并让下一次 ApplySkin 换回不透明底色。
        CAND_DIAG_LOGF(L"candidate-d2d backdrop composition unavailable, falling back to swap chain");
        backdropUnavailable_ = true;
        backdropActive_ = false;
        lastSkinFingerprint_.clear();
        impl_->resources.SetBackdropComposition(false);
        if (!impl_->resources.EnsureForComposition(RenderHost()))
        {
            return false;
        }
    }
    impl_->resources.Resize(width, height);
    // Samples the animation clock for this frame and starts the next-frame deadline over.
    const auto effectTime = msimeui::DeviceResources::AnimationClock::now();
    impl_->resources.BeginFrame();
    impl_->resources.SetFrameTime(effectTime);
    impl_->scene.SetTypedStarTime(effectTime);
    if (!impl_->resources.BeginDraw())
    {
        return false;
    }
    ID2D1RenderTarget *target = impl_->resources.GetRenderTarget();
    target->Clear(D2D1::ColorF(0, 0.0f));
    const float dpi = impl_->window->GetDpi();
    if (msimeui::Scene *scene = impl_->window->GetScene())
    {
        float layoutW = msimeui::PixelsToDips(static_cast<float>(width), dpi);
        float layoutH = msimeui::PixelsToDips(static_cast<float>(height), dpi);
        // Host HWND is larger than the card (shadow padding, 64px buckets, and a
        // grow-only size while typing). Stretching the scene to that HWND fills
        // the rounded card with empty space. Keep layout at the measured DIP size.
        if (!impl_->hostExpandedForMenu && lastLayoutWidthDip_ > 0.0f && lastLayoutHeightDip_ > 0.0f)
        {
            layoutW = lastLayoutWidthDip_;
            layoutH = lastLayoutHeightDip_;
        }
        scene->EnsureLayout({layoutW, layoutH});
        scene->Render(impl_->resources);
    }
    if (backdropActive_ && impl_->card)
    {
        // 和这一帧的内容同一次提交，卡片怎么伸缩毛玻璃都贴着它。
        impl_->resources.SetBackdrop(impl_->card->GetBounds(), backdropRadiusDip_);
    }
    const HRESULT hr = impl_->resources.EndDraw();
    if (hr == D2DERR_RECREATE_TARGET)
    {
        impl_->resources.DiscardTarget();
        return false;
    }
    if (FAILED(hr))
        return false;
    if (FAILED(impl_->resources.Present()))
    {
        impl_->resources.DiscardTarget();
        return false;
    }
    UpdateInputRegion(rc, dpi);
    ScheduleAnimationFrame();
    return true;
}

void CandidatePresenter::ScheduleAnimationFrame()
{
    if (!hwnd_ || !impl_ || !impl_->window)
    {
        return;
    }
    const msimeui::Scene *scene = impl_->window->GetScene();
    auto deadline = scene ? scene->GetNextFrameDeadline() : std::nullopt;
    const auto starDeadline = impl_->scene.NextTypedStarFrameDeadline();
    if (starDeadline && (!deadline || *starDeadline < *deadline))
        deadline = starDeadline;
    // While placing, PlaceAndShow presents and schedules once the host is visible; a hidden or
    // parked host has nothing on screen to animate.
    if (!deadline || placingHost_ || !::is_global_wnd_cand_shown || !IsWindowVisible(hwnd_))
    {
        StopAnimationFrames();
        return;
    }
    *deadline = CandidateAnimationScheduler::YieldIfOverdue(*deadline, CandidateAnimationScheduler::Clock::now());
    // Keep a pending earlier frame when input/paint presents in between. The
    // worker only posts a notification; all scene sampling and drawing stay here.
    if (impl_->animationScheduler.Schedule(*deadline))
    {
        KillTimer(hwnd_, kCandidateAnimationTimerId);
        return;
    }
    // Resource creation/arming failure retains the original HWND timer fallback.
    const auto wait =
        std::chrono::ceil<std::chrono::milliseconds>(*deadline - msimeui::DeviceResources::AnimationClock::now());
    const UINT delay = static_cast<UINT>((std::clamp)(wait.count(), static_cast<long long>(USER_TIMER_MINIMUM),
                                                      static_cast<long long>(USER_TIMER_MAXIMUM)));
    // One shot per frame, replacing any pending one. A little slack lets Windows batch the wake-up
    // with others without visibly changing the frame timing.
    SetCoalescableTimer(hwnd_, kCandidateAnimationTimerId, delay, nullptr, (std::min)(delay / 10U, 8U));
}

void CandidatePresenter::StopAnimationFrames()
{
    if (impl_)
        impl_->animationScheduler.Cancel();
    if (hwnd_)
    {
        KillTimer(hwnd_, kCandidateAnimationTimerId);
    }
}

void CandidatePresenter::PresentEmptyFrame()
{
    if (!bound_ || !impl_)
    {
        return;
    }
    if (!impl_->resources.BeginDraw())
    {
        return;
    }
    impl_->resources.GetRenderTarget()->Clear(D2D1::ColorF(0, 0.0f));
    impl_->resources.SetBackdrop({}, 0.0f);
    if (impl_->resources.EndDraw() == D2DERR_RECREATE_TARGET)
    {
        impl_->resources.DiscardTarget();
        return;
    }
    impl_->resources.Present();
}

void CandidatePresenter::ArmHoverIfPointerMoved()
{
    POINT now{};
    if (!GetCursorPos(&now))
    {
        return;
    }
    const int dx = now.x - hoverBaseline_.x;
    const int dy = now.y - hoverBaseline_.y;
    if (dx * dx + dy * dy < 4)
    {
        return;
    }
    hoverArmed_ = true;
    if (impl_ && impl_->list)
    {
        impl_->list->SetHoverEnabled(true);
    }
    if (impl_ && impl_->pager)
    {
        impl_->pager->SetHoverEnabled(true);
    }
    if (impl_ && impl_->expandBody)
    {
        impl_->expandGrid->SetHoverEnabled(true);
        impl_->expandToggle->SetHoverEnabled(true);
    }
}

void CandidatePresenter::NoteHoverOverItem(POINT clientPoint)
{
    // 指针只是从候选窗上划过不算选词，要真的停到某个候选上才冻结这一页的顺序。
    const std::uint64_t generation = Global::rendered_candidate_page_generation.load(std::memory_order_acquire);
    if (generation == hoverNotedGeneration_ || !impl_ || !impl_->list || !impl_->window)
    {
        return;
    }
    const msimeui::PointF point = impl_->window->ClientPixelsToDips(clientPoint);
    for (size_t index = 0; impl_->list->GetItem(index) != nullptr; ++index)
    {
        const msimeui::RectF bounds = impl_->list->GetItemBounds(index);
        if (point.x >= bounds.x && point.x < bounds.x + bounds.width && point.y >= bounds.y &&
            point.y < bounds.y + bounds.height)
        {
            FanyNamedPipe::NoteCandidateUiInteraction(generation);
            hoverNotedGeneration_ = generation;
            return;
        }
    }
}

bool CandidatePresenter::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_DESTROY || message == WM_NCDESTROY)
    {
        // Invalidate queued generations and join the worker before this HWND
        // can be destroyed or reused, including after a partially failed Bind.
        StopAnimationFrames();
        if (impl_)
        {
            impl_->animationScheduler.Bind(nullptr, 0);
            if (impl_->window)
                impl_->window->AdoptExistingHwnd(nullptr);
            impl_.reset();
        }
        bound_ = false;
        animationClockRunning_ = false;
        hasPlacementTrace_ = false;
        hwnd_ = nullptr;
        ::is_global_wnd_cand_shown = false;
        Global::SetCandidateWindowRenderedVisible(false);
        // The host still owns destruction (including WM_DESTROY's PostQuitMessage).
        return false;
    }
    if (!bound_ || !impl_ || !impl_->window)
    {
        return false;
    }
    switch (message)
    {
    case WM_WINDOWPOSCHANGED:
        if (impl_->settingInputRegion)
            return true;
        SyncVisualHost();
        return false;
    case WM_SETTINGCHANGE: {
        const bool previouslyAnimated = impl_->resources.AreAnimationsEnabled();
        impl_->resources.SetAnimationsEnabled(skinAnimates_ && SystemAnimationsEnabled());
        if (previouslyAnimated != impl_->resources.AreAnimationsEnabled() && ::is_global_wnd_cand_shown)
            InvalidateRect(hwnd_, nullptr, FALSE);
        // The host can still handle other system settings carried by this message.
        return false;
    }
    case kCandidateAnimationFrameMessage:
        if (impl_->animationScheduler.ConsumeMessage(wParam, lParam))
        {
            if (::is_global_wnd_cand_shown && !placingHost_ && IsWindowVisible(hwnd_))
                Present();
            else
                StopAnimationFrames();
        }
        return true;
    case WM_ERASEBKGND:
        return true;
    case WM_TIMER:
        if (wParam != kCandidateAnimationTimerId)
        {
            return false;
        }
        // One-shot: the Present below schedules the next frame if anything still animates.
        StopAnimationFrames();
        if (::is_global_wnd_cand_shown && !placingHost_)
        {
            Present();
        }
        return true;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd_, &ps);
        const bool presented = Present();
        EndPaint(hwnd_, &ps);
        // BeginPaint consumed the old dirty region. Retain a retry on render
        // failure, and leave any invalidation raised during rendering intact.
        if (!presented)
            InvalidateRect(hwnd_, nullptr, FALSE);
        return true;
    }
    case WM_SIZE:
        if (::is_global_wnd_cand_shown)
        {
            impl_->resources.Resize(static_cast<UINT>(LOWORD(lParam)), static_cast<UINT>(HIWORD(lParam)));
            if (!placingHost_)
            {
                Present();
            }
        }
        return true;
    case WM_MOUSEMOVE:
        ArmHoverIfPointerMoved();
        if (!hoverArmed_ && !(impl_ && impl_->contextMenuOpen))
        {
            return true;
        }
        if (hoverArmed_)
        {
            NoteHoverOverItem(POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        }
        impl_->window->DispatchImportedMessage(message, wParam, lParam);
        Present();
        return true;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MOUSELEAVE:
        impl_->window->DispatchImportedMessage(message, wParam, lParam);
        Present();
        return true;
    case WM_TOGGLE_CANDIDATE_EXPAND:
        ToggleExpanded();
        return true;
    case WM_MOUSEWHEEL: {
        if (impl_->expandBody && expanded_)
        {
            // 卷轴展开皮肤展开时：滚轮上下滚动面板，不翻页，也不受「滚轮翻页」开关约束。
            // 收起时和其他皮肤一样按下面的规则翻页。
            wheelDeltaAccumulator_ = 0;
            if (!::is_global_wnd_cand_shown)
            {
                return true;
            }
            if (impl_->contextMenuOpen)
            {
                CloseContextMenu(true);
                return true;
            }
            ScrollExpanded(GET_WHEEL_DELTA_WPARAM(wParam));
            return true;
        }
        if (!GetConfiguredPagingMouseWheelEnabled())
        {
            // Leave the message to DefWindowProc, exactly as before the feature
            // existed. WM_PAGE_CANDIDATE checks the same setting for both hosts;
            // this early-out only keeps a disabled wheel from being swallowed.
            wheelDeltaAccumulator_ = 0;
            return false;
        }
        if (!::is_global_wnd_cand_shown)
        {
            // Hide() only parks the host off-screen, so a wheel message posted
            // just before the page went away can still arrive here.
            wheelDeltaAccumulator_ = 0;
            return true;
        }
        if (impl_->contextMenuOpen)
        {
            // Scrolling dismisses the open context menu and consumes the event.
            wheelDeltaAccumulator_ = 0;
            CloseContextMenu(true);
            return true;
        }
        const CandidateWheel::PagingSteps steps =
            CandidateWheel::ConsumeWheelDelta(wheelDeltaAccumulator_, GET_WHEEL_DELTA_WPARAM(wParam), WHEEL_DELTA);
        // Route through the host WndProc like every other candidate UI action
        // instead of reaching into the IPC layer from the window layer.
        if (steps.page_up > 0)
        {
            PostMessageW(hwnd_, WM_PAGE_CANDIDATE, CANDIDATE_PAGE_PREVIOUS, steps.page_up);
        }
        if (steps.page_down > 0)
        {
            PostMessageW(hwnd_, WM_PAGE_CANDIDATE, CANDIDATE_PAGE_NEXT, steps.page_down);
        }
        return true;
    }
    default:
        return false;
    }
}

CandidatePresenter::~CandidatePresenter() = default;
