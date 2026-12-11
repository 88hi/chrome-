#include "uia.h"

#include <dwmapi.h>
#include <uiautomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "com_initializer.h"
#include "utils.h"

namespace {

using Microsoft::WRL::ComPtr;

class ScopedVariant {
 public:
  ScopedVariant() { VariantInit(&value_); }
  ~ScopedVariant() { VariantClear(&value_); }
  ScopedVariant(const ScopedVariant&) = delete;
  ScopedVariant& operator=(const ScopedVariant&) = delete;
  ScopedVariant(ScopedVariant&&) = delete;
  ScopedVariant& operator=(ScopedVariant&&) = delete;

  VARIANT* Ptr() { return &value_; }
  VARIANT& Ref() { return value_; }

 private:
  VARIANT value_;
};

struct CachedClassConditions {
  ComPtr<IUIAutomationCondition> tab_strip_drag_context;
  ComPtr<IUIAutomationCondition> horizontal_tab_container;
  ComPtr<IUIAutomationCondition> unpinned_tab_container_view;
  ComPtr<IUIAutomationCondition> tab;
  ComPtr<IUIAutomationCondition> tab_view;
  ComPtr<IUIAutomationCondition> tab_close_button;
  ComPtr<IUIAutomationCondition> bookmark_button;
  ComPtr<IUIAutomationCondition> home_button;
  ComPtr<IUIAutomationCondition> menu_item_view;
  ComPtr<IUIAutomationCondition> tab_strip_control_button;
  ComPtr<IUIAutomationCondition> new_tab_button;
};

enum class TabContainerKind {
  kHorizontal,
  // Chrome 151 rebuilt the vertical strip on the unified TabCollectionNode
  // system (chrome/browser/ui/views/tabs/common/tab_strip_view.h): the
  // container is `UnpinnedTabContainerView` and tabs are `TabView`. The
  // horizontal strip moves to the same classes once
  // `tabs::kTabStripUnification` ships enabled.
  kUnified,
};

struct TabContainer {
  ComPtr<IUIAutomationElement> element;
  TabContainerKind kind = TabContainerKind::kHorizontal;
};

// Tab UI resolved for one top-level window, kept until validation fails or
// the window/fullscreen state changes. UIA elements are live references, so
// property reads on cached elements (bounding rectangles in particular) track
// resizes without re-resolving; staleness is detected by rectangle checks in
// `GetValidatedTabUi`, not by failing reads.
struct TabUiCache {
  HWND window = nullptr;
  bool fullscreen = false;
  // Windows without tab UI (popups, app windows) would re-run the resolve on
  // every click; remember the failure and retry at most once a second.
  ULONGLONG retry_after_ticks = 0;
  // Null when the container came from the fullscreen raw-view fallback (the
  // control view hides the tab strip region there).
  ComPtr<IUIAutomationElement> region;
  TabContainer container;
};

// TODO: Evaluate `IUIAutomationCacheRequest` and `BuildCache` for tab
// enumeration if tab scans become a measurable hot path.
struct UiaSession {
  ComInitializer com_initializer;
  bool init_attempted = false;
  bool init_succeeded = false;
  ComPtr<IUIAutomation> automation;
  ComPtr<IUIAutomationTreeWalker> control_view_walker;
  ComPtr<IUIAutomationTreeWalker> raw_view_walker;
  // Tree filter set to the true condition: the `BuildCache` variants of
  // `FindFirst`/`FindAll` then search the raw view.
  ComPtr<IUIAutomationCacheRequest> raw_view_request;
  CachedClassConditions class_conditions;
  TabUiCache tab_ui_cache;
};

UiaSession& GetThreadLocalUiaSession() {
  // UI Automation proxies can block while being released from Chrome's UI
  // thread during process teardown. Keep the apartment-bound session isolated
  // per thread, but intentionally give it process lifetime so no COM cleanup
  // runs from the injected DLL's TLS teardown path. Windows reclaims the
  // allocation and COM references when the process exits.
  thread_local UiaSession* session = new UiaSession;
  return *session;
}

bool CreateClassCondition(const ComPtr<IUIAutomation>& automation,
                          std::wstring_view class_name,
                          ComPtr<IUIAutomationCondition>* condition) {
  if (!automation || class_name.empty() || !condition) {
    return false;
  }

  ScopedVariant value;
  value.Ref().vt = VT_BSTR;
  value.Ref().bstrVal = SysAllocStringLen(class_name.data(),
                                          static_cast<UINT>(class_name.size()));
  if (!value.Ref().bstrVal) {
    return false;
  }

  return SUCCEEDED(
      automation->CreatePropertyCondition(UIA_ClassNamePropertyId, value.Ref(),
                                          condition->ReleaseAndGetAddressOf()));
}

bool InitializeClassConditions(UiaSession* session) {
  if (!session || !session->automation) {
    return false;
  }

  auto& conditions = session->class_conditions;
  // Chrome 158 merged TabContainerImpl into TabContainer. Both names are
  // needed while stable Chrome still uses the subclass: crrev.com/c/8625829.
  ComPtr<IUIAutomationCondition> tab_container;
  ComPtr<IUIAutomationCondition> tab_container_impl;
  if (!CreateClassCondition(session->automation, L"TabContainer",
                            &tab_container) ||
      !CreateClassCondition(session->automation, L"TabContainerImpl",
                            &tab_container_impl) ||
      FAILED(session->automation->CreateOrCondition(
          tab_container.Get(), tab_container_impl.Get(),
          conditions.horizontal_tab_container.ReleaseAndGetAddressOf()))) {
    return false;
  }

  ComPtr<IUIAutomationCondition> legacy_new_tab_button;
  if (!CreateClassCondition(session->automation, L"TabStripControlButton",
                            &conditions.tab_strip_control_button) ||
      !CreateClassCondition(session->automation, L"NewTabButton",
                            &legacy_new_tab_button) ||
      FAILED(session->automation->CreateOrCondition(
          conditions.tab_strip_control_button.Get(),
          legacy_new_tab_button.Get(),
          conditions.new_tab_button.ReleaseAndGetAddressOf()))) {
    return false;
  }

  return CreateClassCondition(session->automation,
                              L"TabStrip::TabDragContextImpl",
                              &conditions.tab_strip_drag_context) &&
         CreateClassCondition(session->automation, L"UnpinnedTabContainerView",
                              &conditions.unpinned_tab_container_view) &&
         CreateClassCondition(session->automation, L"Tab", &conditions.tab) &&
         CreateClassCondition(session->automation, L"TabView",
                              &conditions.tab_view) &&
         CreateClassCondition(session->automation, L"TabCloseButton",
                              &conditions.tab_close_button) &&
         CreateClassCondition(session->automation, L"BookmarkButton",
                              &conditions.bookmark_button) &&
         CreateClassCondition(session->automation, L"HomeButton",
                              &conditions.home_button) &&
         CreateClassCondition(session->automation, L"MenuItemView",
                              &conditions.menu_item_view);
}

UiaSession* GetUiaSession() {
  auto& session = GetThreadLocalUiaSession();
  if (session.init_attempted) {
    return session.init_succeeded ? &session : nullptr;
  }
  session.init_attempted = true;

  if (!session.com_initializer.IsInitialized()) {
    DebugLog(L"UIA: COM initialization failed");
    return nullptr;
  }

  if (FAILED(CoCreateInstance(
          CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
          IID_PPV_ARGS(session.automation.ReleaseAndGetAddressOf())))) {
    DebugLog(L"UIA: CoCreateInstance(CUIAutomation) failed");
    return nullptr;
  }

  if (FAILED(session.automation->get_ControlViewWalker(
          &session.control_view_walker)) ||
      !session.control_view_walker) {
    DebugLog(L"UIA: get_ControlViewWalker failed");
    return nullptr;
  }

  if (FAILED(session.automation->get_RawViewWalker(&session.raw_view_walker)) ||
      !session.raw_view_walker) {
    DebugLog(L"UIA: get_RawViewWalker failed");
    return nullptr;
  }

  ComPtr<IUIAutomationCondition> true_condition;
  if (FAILED(session.automation->CreateCacheRequest(
          session.raw_view_request.ReleaseAndGetAddressOf())) ||
      FAILED(session.automation->CreateTrueCondition(
          true_condition.ReleaseAndGetAddressOf())) ||
      FAILED(session.raw_view_request->put_TreeFilter(true_condition.Get()))) {
    DebugLog(L"UIA: failed to create raw view cache request");
    return nullptr;
  }

  if (!InitializeClassConditions(&session)) {
    DebugLog(L"UIA: failed to cache class conditions");
    return nullptr;
  }

  session.init_succeeded = true;
  return &session;
}

class ScopedBstr {
 public:
  ScopedBstr() = default;
  ~ScopedBstr() { SysFreeString(bstr_); }
  ScopedBstr(const ScopedBstr&) = delete;
  ScopedBstr& operator=(const ScopedBstr&) = delete;

  BSTR* Receive() { return &bstr_; }
  BSTR Get() const { return bstr_; }
  UINT Length() const { return SysStringLen(bstr_); }
  explicit operator bool() const { return bstr_ != nullptr; }

 private:
  BSTR bstr_ = nullptr;
};

ComPtr<IUIAutomationElement> GetFocusedElement(const UiaSession& session) {
  ComPtr<IUIAutomationElement> focused;
  if (FAILED(session.automation->GetFocusedElement(
          focused.ReleaseAndGetAddressOf())) ||
      !focused) {
    return nullptr;
  }
  return focused;
}

ComPtr<IUIAutomationElement> GetElementFromWindow(const UiaSession& session,
                                                  HWND hwnd) {
  if (!hwnd) {
    return nullptr;
  }

  ComPtr<IUIAutomationElement> element;
  if (FAILED(session.automation->ElementFromHandle(
          hwnd, element.ReleaseAndGetAddressOf())) ||
      !element) {
    return nullptr;
  }
  return element;
}

std::optional<std::wstring> GetStringProperty(
    const ComPtr<IUIAutomationElement>& element,
    PROPERTYID property_id) {
  if (!element) {
    return std::nullopt;
  }

  ScopedVariant property;
  if (FAILED(element->GetCurrentPropertyValue(property_id, property.Ptr())) ||
      property.Ref().vt != VT_BSTR || !property.Ref().bstrVal) {
    return std::nullopt;
  }
  return std::wstring(property.Ref().bstrVal);
}

bool HasClassName(
    const ComPtr<IUIAutomationElement>& element,
    std::initializer_list<std::wstring_view> expected_class_names) {
  if (!element) {
    return false;
  }

  ScopedBstr class_name;
  if (FAILED(element->get_CurrentClassName(class_name.Receive())) ||
      !class_name) {
    return false;
  }

  const std::wstring_view class_name_view(class_name.Get(),
                                          class_name.Length());
  return std::ranges::contains(expected_class_names, class_name_view);
}

ComPtr<IUIAutomationElement> FindBrowserViewFromTopChrome(
    const UiaSession& session,
    HWND window) {
  RECT client_rect;
  if (!window || !GetClientRect(window, &client_rect) ||
      client_rect.right - client_rect.left <= 1 ||
      client_rect.bottom - client_rect.top <= 1) {
    return nullptr;
  }

  POINT point{client_rect.left + 1, client_rect.top + 1};
  if (!ClientToScreen(window, &point)) {
    return nullptr;
  }

  // In a normal tabbed window, the top-left client point stays on browser
  // chrome above the find widget. Require the exact top-level Views HWND so
  // point lookup cannot start from a hosted child such as web content.
  const HWND point_window = WindowFromPoint(point);
  if (point_window != window || !IsChromeWindow(point_window)) {
    return nullptr;
  }

  ComPtr<IUIAutomationElement> element;
  if (FAILED(session.automation->ElementFromPoint(
          point, element.ReleaseAndGetAddressOf())) ||
      !element) {
    return nullptr;
  }

  constexpr int kMaxAncestorDepth = 12;
  for (int depth = 0; element && depth < kMaxAncestorDepth; ++depth) {
    if (HasClassName(element, {L"BrowserView"})) {
      return element;
    }

    ComPtr<IUIAutomationElement> parent;
    if (FAILED(session.control_view_walker->GetParentElement(
            element.Get(), parent.ReleaseAndGetAddressOf()))) {
      return nullptr;
    }
    element = std::move(parent);
  }
  return nullptr;
}

bool IsValidBookmark(const ComPtr<IUIAutomationElement>& element) {
  if (!HasClassName(element, {L"BookmarkButton", L"MenuItemView"})) {
    return false;
  }
  const auto full_description =
      GetStringProperty(element, UIA_FullDescriptionPropertyId);
  if (!full_description) {
    return false;
  }
  const std::wstring_view view(*full_description);
  return !view.starts_with(L"javascript:") &&
         (view.contains(L':') || view.contains(L'.'));
}

// Walker-based traversal has a blind spot on Chrome 152+'s unified tab strip:
// Chromium materializes the accessibility subtree below `TabStripView`
// lazily, and until a scoped FindFirst/FindAll has touched it, walker
// navigation (raw and control view alike) reports the node as childless --
// Find queries reach the tabs regardless. Callers must therefore only anchor
// this traversal on containers that were themselves resolved via a scoped
// Find (`FindTabContainerInRegion` guarantees that order); anchoring on a
// walker-discovered node such as `TabStripView` can silently count zero.
// Observed on Canary 152.0.7956.0 while debugging issue #275.
template <typename Visitor>
bool TraverseDescendantsRaw(const UiaSession& session,
                            const ComPtr<IUIAutomationElement>& root,
                            Visitor visitor) {
  if (!root || !session.raw_view_walker) {
    return false;
  }

  std::vector<ComPtr<IUIAutomationElement>> stack;
  auto push_children = [&](const ComPtr<IUIAutomationElement>& parent) {
    ComPtr<IUIAutomationElement> child;
    if (FAILED(session.raw_view_walker->GetFirstChildElement(
            parent.Get(), child.ReleaseAndGetAddressOf()))) {
      return;
    }
    while (child) {
      stack.emplace_back(child);
      ComPtr<IUIAutomationElement> next;
      if (FAILED(session.raw_view_walker->GetNextSiblingElement(
              child.Get(), next.ReleaseAndGetAddressOf()))) {
        break;
      }
      child = std::move(next);
    }
  };

  // Seed the stack with root's direct children, not root itself, so the
  // visitor is only called on actual descendants.
  push_children(root);

  while (!stack.empty()) {
    auto node = std::move(stack.back());
    stack.pop_back();
    if (visitor(node)) {
      return true;
    }

    push_children(node);
  }

  return false;
}

ComPtr<IUIAutomationElement> FindFirstDescendantByClass(
    const ComPtr<IUIAutomationElement>& root,
    const ComPtr<IUIAutomationCondition>& class_condition) {
  if (!root || !class_condition) {
    return nullptr;
  }

  ComPtr<IUIAutomationElement> hit;
  if (FAILED(root->FindFirst(TreeScope_Subtree, class_condition.Get(),
                             hit.ReleaseAndGetAddressOf()))) {
    return nullptr;
  }
  return hit;
}

std::optional<int> CountDescendantsByClassRaw(
    const UiaSession& session,
    const ComPtr<IUIAutomationElement>& root,
    std::wstring_view class_name) {
  if (!root || !session.raw_view_walker) {
    return std::nullopt;
  }

  int count = 0;
  TraverseDescendantsRaw(session, root, [&](const auto& node) {
    if (HasClassName(node, {class_name})) {
      ++count;
    }
    return false;
  });
  return count;
}

ComPtr<IUIAutomationElement> FindSiblingByClasses(
    const UiaSession& session,
    const ComPtr<IUIAutomationElement>& element,
    std::initializer_list<std::wstring_view> class_names) {
  if (!element || !session.control_view_walker) {
    return nullptr;
  }

  for (const bool forward : {true, false}) {
    ComPtr<IUIAutomationElement> current;
    HRESULT hr = forward
                     ? session.control_view_walker->GetNextSiblingElement(
                           element.Get(), current.ReleaseAndGetAddressOf())
                     : session.control_view_walker->GetPreviousSiblingElement(
                           element.Get(), current.ReleaseAndGetAddressOf());
    while (SUCCEEDED(hr) && current) {
      if (HasClassName(current, class_names)) {
        return current;
      }

      ComPtr<IUIAutomationElement> next;
      hr = forward ? session.control_view_walker->GetNextSiblingElement(
                         current.Get(), next.ReleaseAndGetAddressOf())
                   : session.control_view_walker->GetPreviousSiblingElement(
                         current.Get(), next.ReleaseAndGetAddressOf());
      current = std::move(next);
    }
  }

  return nullptr;
}

// True when the element roots a hosted-HWND subtree (its native window
// handle is set). Views elements are virtual children of the top-level
// window and report no handle of their own.
bool HasNativeWindowHandle(const ComPtr<IUIAutomationElement>& element) {
  if (!element) {
    return false;
  }

  UIA_HWND native_window = nullptr;
  if (FAILED(element->get_CurrentNativeWindowHandle(&native_window))) {
    return false;
  }
  return native_window != nullptr;
}

// Breadth-first search for the first descendant whose class name is in
// `target_class_names`, restricted to the browser chrome.

// `FindFirst(TreeScope_Subtree)` from the window root is pre-order, and the
// web-content branch precedes the tab strip there (`BrowserView` children in
// order: `TopContainerView`, the content `View ▸ MultiContentsView ▸
// Document`, and only then `HorizontalTabStripRegionView`. Every such search
// walked the entire renderer accessibility tree, and the first touch of web
// content makes Chromium turn on `AXMode::kWebContents` for the rest of the
// session, after which the renderer maintains a full accessibility tree for
// every page (ui/accessibility/platform/ax_platform.h,
// `OnPropertiesUsedInWebContent`). That combination was the DOM-heavy-page
// click/resize/scroll lag of issue #270.

// BFS reaches the tab strip region at its shallow depth after a couple dozen
// class reads without entering sibling subtrees, and web content stays
// structurally unreachable: the walk never descends into an element hosting
// its own HWND (`Intermediate D3D Window`, the WebContents host
// `Chrome_WidgetWin_1`, `Chrome_RenderWidgetHostHWND`) nor into the known
// content-branch views, and `max_visited`/depth budgets bound the walk even
// if a future Chrome reshuffles the tree.
ComPtr<IUIAutomationElement> FindShallowDescendantByClasses(
    IUIAutomationTreeWalker* walker,
    const ComPtr<IUIAutomationElement>& anchor,
    std::initializer_list<std::wstring_view> target_class_names,
    int max_visited) {
  if (!walker || !anchor) {
    return nullptr;
  }

  constexpr int kMaxDepth = 12;

  struct QueuedElement {
    ComPtr<IUIAutomationElement> element;
    int depth;
  };
  std::vector<QueuedElement> queue;
  size_t next_index = 0;

  auto enqueue_children = [&](const ComPtr<IUIAutomationElement>& parent,
                              int depth) {
    ComPtr<IUIAutomationElement> child;
    if (FAILED(walker->GetFirstChildElement(parent.Get(),
                                            child.ReleaseAndGetAddressOf()))) {
      return;
    }
    while (child) {
      queue.push_back({child, depth});
      ComPtr<IUIAutomationElement> sibling;
      if (FAILED(walker->GetNextSiblingElement(
              child.Get(), sibling.ReleaseAndGetAddressOf()))) {
        break;
      }
      child = std::move(sibling);
    }
  };

  enqueue_children(anchor, 1);

  int visited = 0;
  while (next_index < queue.size()) {
    // Moved (not referenced) out of the queue: enqueue_children() below can
    // reallocate `queue`, which would invalidate a reference into it.
    const QueuedElement current = std::move(queue[next_index]);
    ++next_index;
    if (++visited > max_visited) {
      DebugLog(L"UIA: chrome-only BFS exhausted its element budget");
      return nullptr;
    }

    ScopedBstr class_name;
    if (FAILED(current.element->get_CurrentClassName(class_name.Receive()))) {
      continue;
    }
    const std::wstring_view class_name_view =
        class_name ? std::wstring_view(class_name.Get(), class_name.Length())
                   : std::wstring_view();
    if (std::ranges::contains(target_class_names, class_name_view)) {
      return current.element;
    }

    if (current.depth >= kMaxDepth) {
      continue;
    }
    if (std::ranges::contains(
            std::initializer_list<std::wstring_view>{
                L"MultiContentsView", L"WebView", L"ContentsWebView"},
            class_name_view) ||
        HasNativeWindowHandle(current.element)) {
      continue;
    }
    enqueue_children(current.element, current.depth + 1);
  }

  return nullptr;
}

TreeScope GetTabElementScope(TabContainerKind kind) {
  // Horizontal tabs are direct children of the trusted container. Unified
  // (vertical) tabs are found with a subtree search once the container is
  // known to be credible.
  return kind == TabContainerKind::kHorizontal ? TreeScope_Children
                                               : TreeScope_Subtree;
}

std::wstring_view GetTabElementClassName(TabContainerKind kind) {
  switch (kind) {
    case TabContainerKind::kHorizontal:
      return L"Tab";
    case TabContainerKind::kUnified:
      return L"TabView";
  }
  return L"Tab";
}

const ComPtr<IUIAutomationCondition>& GetTabElementCondition(
    const UiaSession& session,
    TabContainerKind kind) {
  switch (kind) {
    case TabContainerKind::kHorizontal:
      return session.class_conditions.tab;
    case TabContainerKind::kUnified:
      return session.class_conditions.tab_view;
  }
  return session.class_conditions.tab;
}

bool IsWindowFullScreen(HWND hwnd) {
  RECT window_rect;
  if (!GetWindowRect(hwnd, &window_rect)) {
    return false;
  }

  const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  if (!monitor) {
    return false;
  }

  MONITORINFO monitor_info = {sizeof(monitor_info)};
  if (!GetMonitorInfoW(monitor, &monitor_info)) {
    return false;
  }

  return window_rect.left == monitor_info.rcMonitor.left &&
         window_rect.top == monitor_info.rcMonitor.top &&
         window_rect.right == monitor_info.rcMonitor.right &&
         window_rect.bottom == monitor_info.rcMonitor.bottom;
}

// Resolves the tab container inside an already validated tab strip region.
// The region subtree is content-free, so scoped `FindFirst` is safe here. Trust
// is anchored on the region itself: popup windows expose no
// `HorizontalTabStripRegionViewOld`/`VerticalTabStripRegionView`, so tab-like
// nodes elsewhere can never be misclassified as a tab strip.
std::optional<TabContainer> FindTabContainerInRegion(
    const UiaSession& session,
    const ComPtr<IUIAutomationElement>& region,
    bool vertical) {
  if (vertical) {
    // The vertical strip is the unified TabCollectionNode system: the subtree
    // is `TabStripView ▸ ScrollView ▸ Viewport ▸ UnpinnedTabContainerView ▸
    // TabView`. Anchoring on the unpinned container keeps pinned tabs (a
    // sibling `PinnedTabContainerView`) out of hit-testing and counts.
    // The scoped `FindFirst` also matters functionally: Chromium materializes
    // this subtree lazily, and tree-walker navigation below `TabStripView`
    // returns no children until a scoped Find query has touched it.
    if (const auto container = FindFirstDescendantByClass(
            region, session.class_conditions.unpinned_tab_container_view)) {
      return TabContainer{container, TabContainerKind::kUnified};
    }
    return std::nullopt;
  }

  if (const auto tab_strip = FindFirstDescendantByClass(
          region, session.class_conditions.tab_strip_drag_context)) {
    if (const auto container = FindSiblingByClasses(
            session, tab_strip, {L"TabContainer", L"TabContainerImpl"})) {
      DebugLog(L"UIA: resolved horizontal tab container via sibling");
      return TabContainer{container, TabContainerKind::kHorizontal};
    }
  }

  if (const auto container = FindFirstDescendantByClass(
          region, session.class_conditions.horizontal_tab_container)) {
    DebugLog(L"UIA: resolved horizontal tab container via descendant");
    return TabContainer{container, TabContainerKind::kHorizontal};
  }
  DebugLog(L"UIA: horizontal tab container not found");
  return std::nullopt;
}

// Chrome 152 renamed `HorizontalTabStripRegionView` to
// `HorizontalTabStripRegionViewOld` and put a rewritten
// `HorizontalTabStripRegionViewNew` behind `tabs::kTabStripUnification`
// (crrev.com/c/7963961, chrome/browser/ui/views/frame/
// horizontal_tab_strip_region_view.h). The flagged `New` view hosts a
// different subtree (TabCollectionNode) and needs its own container
// resolution once it ships enabled.
ComPtr<IUIAutomationElement> FindTabStripRegion(
    const UiaSession& session,
    const ComPtr<IUIAutomationElement>& anchor) {
  return FindShallowDescendantByClasses(
      session.control_view_walker.Get(), anchor,
      {L"HorizontalTabStripRegionViewOld", L"VerticalTabStripRegionView"},
      /*max_visited=*/256);
}

TabUiCache* ResolveTabUi(UiaSession* session, HWND hwnd) {
  TabUiCache& cache = session->tab_ui_cache;
  const bool fullscreen = IsWindowFullScreen(hwnd);
  if (cache.window == hwnd && cache.fullscreen == fullscreen) {
    if (cache.container.element) {
      return &cache;
    }
    if (GetTickCount64() < cache.retry_after_ticks) {
      return nullptr;
    }
  }

  cache = TabUiCache();
  cache.window = hwnd;
  cache.fullscreen = fullscreen;
  cache.retry_after_ticks = GetTickCount64() + 1000;

  const auto window_element = GetElementFromWindow(*session, hwnd);
  if (!window_element) {
    return nullptr;
  }

  auto region = FindTabStripRegion(*session, window_element);
  if (!region && !fullscreen &&
      FindShallowDescendantByClasses(session->control_view_walker.Get(),
                                     window_element, {L"FindBarView"},
                                     /*max_visited=*/32)) {
    // `FindBarHost` owns a separate Widget parented to the browser's native
    // view. While it is visible, `ElementFromHandle` can expose only that
    // widget's UIA fragment instead of `BrowserView`.
    // https://source.chromium.org/chromium/chromium/src/+/main:chrome/browser/ui/views/find_bar_host.cc
    DebugLog(L"UIA: recovering tab UI while find bar is visible");
    const auto browser_view = FindBrowserViewFromTopChrome(*session, hwnd);
    if (!browser_view) {
      DebugLog(L"UIA: failed to recover BrowserView from browser chrome");
      return nullptr;
    }
    region = FindTabStripRegion(*session, browser_view);
    if (!region) {
      DebugLog(L"UIA: recovered BrowserView has no tab strip region");
    }
  }

  if (region) {
    const bool vertical = HasClassName(region, {L"VerticalTabStripRegionView"});
    if (auto container = FindTabContainerInRegion(*session, region, vertical)) {
      cache.region = region;
      cache.container = std::move(*container);
      return &cache;
    }
    return nullptr;
  }

  if (fullscreen) {
    // In fullscreen Chrome hides the tab strip from the control view, so fall
    // back to the raw view -- still the chrome-only walk, with a larger
    // budget because the raw view exposes more nodes per level. Limiting the
    // fallback to fullscreen keeps popups from being misclassified as tabbed
    // browser windows.
    if (const auto container = FindShallowDescendantByClasses(
            session->raw_view_walker.Get(), window_element,
            {L"TabContainer", L"TabContainerImpl", L"UnpinnedTabContainerView"},
            /*max_visited=*/512)) {
      const TabContainerKind kind =
          HasClassName(container, {L"UnpinnedTabContainerView"})
              ? TabContainerKind::kUnified
              : TabContainerKind::kHorizontal;
      cache.container = TabContainer{container, kind};
      DebugLog(L"UIA: resolved fullscreen tab container");
      return &cache;
    }
  }

  return nullptr;
}

// Returns the cached tab UI for `hwnd`, retrying once with a fresh resolve
// when validation fails. `gate_rect` receives the live rectangle of the tab
// strip region (or of the container in the fullscreen fallback) for point
// gating.
//
// A failing read is not a usable staleness signal here: toggling between
// horizontal and vertical tabs keeps both region views alive as `BrowserView`
// children and only destroys/recreates the inner tab strip
// (`BrowserView::OnVerticalTabStripModeChanged` in
// chrome/browser/ui/views/frame/browser_view.cc), and Chromium's UIA provider
// answers rectangle reads on the hidden region and on the destroyed container
// with S_OK and an empty rectangle rather than an error. Outside fullscreen a
// live tab strip always has a non-empty rectangle, so an empty region or
// container rectangle marks a cache entry orphaned by a layout toggle.
TabUiCache* GetValidatedTabUi(UiaSession* session, HWND hwnd, RECT* gate_rect) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    TabUiCache* ui = ResolveTabUi(session, hwnd);
    if (!ui) {
      return nullptr;
    }

    const ComPtr<IUIAutomationElement>& gate =
        ui->region ? ui->region : ui->container.element;
    if (SUCCEEDED(gate->get_CurrentBoundingRectangle(gate_rect))) {
      if (!ui->region) {
        // Fullscreen raw-view fallback: the auto-hidden strip may
        // legitimately report an empty rectangle, so a successful read stays
        // the only gate.
        return ui;
      }
      RECT container_rect;
      if (!IsRectEmpty(gate_rect) &&
          SUCCEEDED(ui->container.element->get_CurrentBoundingRectangle(
              &container_rect)) &&
          !IsRectEmpty(&container_rect)) {
        return ui;
      }
    }
    session->tab_ui_cache = TabUiCache();
  }
  return nullptr;
}

template <typename Predicate>
ComPtr<IUIAutomationElement> FindFirstInArray(
    const ComPtr<IUIAutomationElementArray>& elements,
    Predicate predicate) {
  if (!elements) {
    return nullptr;
  }

  int length = 0;
  if (FAILED(elements->get_Length(&length))) {
    return nullptr;
  }

  for (int i = 0; i < length; ++i) {
    ComPtr<IUIAutomationElement> element;
    if (FAILED(elements->GetElement(i, element.ReleaseAndGetAddressOf())) ||
        !element) {
      continue;
    }
    if (predicate(element)) {
      return element;
    }
  }
  return nullptr;
}

bool ContainsPoint(const ComPtr<IUIAutomationElement>& element, POINT pt) {
  RECT rect;
  return SUCCEEDED(element->get_CurrentBoundingRectangle(&rect)) &&
         PtInRect(&rect, pt);
}

bool IsSelected(const ComPtr<IUIAutomationElement>& tab) {
  ScopedVariant is_selected;
  return SUCCEEDED(tab->GetCurrentPropertyValue(
             UIA_SelectionItemIsSelectedPropertyId, is_selected.Ptr())) &&
         is_selected.Ref().vt == VT_BOOL &&
         is_selected.Ref().boolVal == VARIANT_TRUE;
}

ComPtr<IUIAutomationElementArray> FindTabElements(
    const UiaSession& session,
    const TabContainer& tab_container) {
  if (!tab_container.element) {
    return nullptr;
  }

  ComPtr<IUIAutomationElementArray> tab_elements;
  if (FAILED(tab_container.element->FindAll(
          GetTabElementScope(tab_container.kind),
          GetTabElementCondition(session, tab_container.kind).Get(),
          tab_elements.ReleaseAndGetAddressOf())) ||
      !tab_elements) {
    return nullptr;
  }

  return tab_elements;
}

bool IsOnTabCloseButton(const UiaSession& session,
                        const ComPtr<IUIAutomationElement>& tab_element,
                        POINT pt) {
  if (!tab_element) {
    return false;
  }

  const auto close_button = FindFirstDescendantByClass(
      tab_element, session.class_conditions.tab_close_button);
  return close_button && ContainsPoint(close_button, pt);
}

// Searches the raw view: fullscreen hides the tab strip from the control
// view, which is the default filter of `FindAll`, so a plain search finds no
// tab there (issue #299). Hit-testing keeps the control view because the
// hidden tabs still report their strip rectangle, which overlaps the
// bookmark bar on the fullscreen New Tab page. The raw view also returns tabs
// hidden in a collapsed group; `IsSelected` filters the result either way.
ComPtr<IUIAutomationElement> FindSelectedTabElement(
    const UiaSession& session,
    const TabContainer& tab_container) {
  ComPtr<IUIAutomationElementArray> tab_elements;
  if (FAILED(tab_container.element->FindAllBuildCache(
          GetTabElementScope(tab_container.kind),
          GetTabElementCondition(session, tab_container.kind).Get(),
          session.raw_view_request.Get(),
          tab_elements.ReleaseAndGetAddressOf()))) {
    return nullptr;
  }
  return FindFirstInArray(tab_elements, IsSelected);
}

std::optional<TabHitResult> BuildTabHitResult(const UiaSession& session,
                                              const TabContainer& tab_container,
                                              POINT pt,
                                              bool need_count,
                                              bool need_close_button) {
  const auto tab_element =
      FindFirstInArray(FindTabElements(session, tab_container),
                       [pt](const ComPtr<IUIAutomationElement>& tab) {
                         return ContainsPoint(tab, pt);
                       });
  if (!tab_element) {
    return std::nullopt;
  }

  int tab_count = 0;
  if (need_count) {
    const auto raw_count =
        CountDescendantsByClassRaw(session, tab_container.element,
                                   GetTabElementClassName(tab_container.kind));
    if (!raw_count) {
      return std::nullopt;
    }
    tab_count = *raw_count;
  }

  TabHitResult hit_result;
  hit_result.tab = tab_element;
  hit_result.tab_count = need_count ? tab_count : 0;
  hit_result.on_close_button =
      need_close_button && IsOnTabCloseButton(session, tab_element, pt);
  return hit_result;
}

// Ancestors of a tab container are all browser chrome, so this climb never
// enters the web content branch.
ComPtr<IUIAutomationElement> FindRawTabStripRegionAncestor(
    const UiaSession& session,
    ComPtr<IUIAutomationElement> element) {
  while (element) {
    ComPtr<IUIAutomationElement> parent;
    if (FAILED(session.raw_view_walker->GetParentElement(
            element.Get(), parent.ReleaseAndGetAddressOf()))) {
      return nullptr;
    }
    if (HasClassName(parent, {L"HorizontalTabStripRegionViewOld",
                              L"VerticalTabStripRegionView"})) {
      return parent;
    }
    element = std::move(parent);
  }
  return nullptr;
}

// The New Tab `TabStripControlButton` sits beside the tab container inside
// the tab strip region, and anchoring there keeps the search out of the
// content branch (a window-root search would cross it, issue #270). The
// fullscreen fallback caches no region, so climb to it in the raw view and
// search it there.
std::optional<std::wstring> GetNewTabButtonName(const UiaSession& session,
                                                const TabUiCache& ui) {
  static std::optional<std::wstring> cached_name;
  if (cached_name.has_value()) {
    return cached_name;
  }

  ComPtr<IUIAutomationElement> button;
  if (ui.region) {
    button = FindFirstDescendantByClass(
        ui.region, session.class_conditions.tab_strip_control_button);
  } else if (const auto region =
                 FindRawTabStripRegionAncestor(session, ui.container.element)) {
    if (FAILED(region->FindFirstBuildCache(
            TreeScope_Subtree,
            session.class_conditions.tab_strip_control_button.Get(),
            session.raw_view_request.Get(), button.ReleaseAndGetAddressOf()))) {
      button = nullptr;
    }
  }
  if (!button) {
    return std::nullopt;
  }

  auto name = GetStringProperty(button, UIA_NamePropertyId);
  if (name && !name->empty()) {
    cached_name = name;
  }
  return cached_name;
}

ComPtr<IUIAutomationElement> FindBookmarkInAnchor(
    const ComPtr<IUIAutomationElement>& anchor,
    const ComPtr<IUIAutomationCondition>& item_condition,
    POINT pt) {
  ComPtr<IUIAutomationElementArray> elements;
  if (FAILED(anchor->FindAll(TreeScope_Subtree, item_condition.Get(),
                             elements.ReleaseAndGetAddressOf())) ||
      !elements) {
    return nullptr;
  }
  return FindFirstInArray(
      elements, [pt](const ComPtr<IUIAutomationElement>& element) {
        return ContainsPoint(element, pt) && IsValidBookmark(element);
      });
}

// True when `window` hosts web content. WebContents on Windows always carries
// a `Chrome_RenderWidgetHostHWND` child HWND, kept by Chromium for
// screen-reader and legacy-trackpad-driver compat
// (content/browser/renderer_host/legacy_render_widget_host_win.h);
// views-only windows such as bookmark folder menus have no child HWNDs at
// all. Should Chromium ever drop the legacy HWND, this check fails open and
// merely restores the pre-gate behavior.
bool WindowHostsWebContent(HWND window) {
  bool found = false;
  EnumChildWindows(
      window,
      [](HWND child, LPARAM param) -> BOOL {
        std::array<wchar_t, 64> class_name{};
        if (GetClassNameW(child, class_name.data(),
                          static_cast<int>(class_name.size())) &&
            std::wstring_view(class_name.data()) ==
                L"Chrome_RenderWidgetHostHWND") {
          *reinterpret_cast<bool*>(param) = true;
          return FALSE;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&found));
  return found;
}

// Resolve a bookmark under `pt` without `ElementFromPoint`, mirroring the tab
// hit-testing approach (see the comment block above `FindTabHitResult`).
// Every scan stays out of web content: the anchored subtrees have no content
// branch, and the discovery walk is the chrome-only BFS.
ComPtr<IUIAutomationElement>
FindBookmarkCoveringPoint(const UiaSession& session, HWND window, POINT pt) {
  const auto window_element = GetElementFromWindow(session, window);
  if (!window_element) {
    return nullptr;
  }

  // Main browser window: anchor the scan to `TopContainerView`, the content-
  // free sibling of the page branch. `BookmarkButton` only ever lives in the
  // bookmark bar beneath it, and the omnibox results popup is mirrored under a
  // different `BrowserRootView` branch (outside `TopContainerView`), so a
  // covered `BookmarkButton` is unambiguous -- no narrowing to
  // `BookmarkBarView` and no former #238 z-order workaround needed. The BFS
  // (not a root-scoped `FindFirst`) matters on windows that lack
  // `TopContainerView`, e.g. undocked DevTools: pre-order `FindFirst` walks
  // the entire renderer tree before failing and switches web-contents
  // accessibility on, the #270 failure mode.
  if (const auto top_container = FindShallowDescendantByClasses(
          session.control_view_walker.Get(), window_element,
          {L"TopContainerView"}, /*max_visited=*/256)) {
    return FindBookmarkInAnchor(top_container,
                                session.class_conditions.bookmark_button, pt);
  }

  // `FindBarHost` is a separate widget positioned from
  // `BrowserView::find_bar_host_view()` (chrome/browser/ui/views/
  // find_bar_host.cc and frame/browser_view.h). While it is visible, UIA can
  // expose only `FindBarView` from the root HWND. Point lookup still reaches
  // uncovered browser chrome, but keep it gated on a Views HWND so a page
  // click never crosses `Chrome_RenderWidgetHostHWND`.
  const HWND point_window = WindowFromPoint(pt);
  if (point_window && IsChromeWindow(point_window)) {
    ComPtr<IUIAutomationElement> pointed;
    if (SUCCEEDED(session.automation->ElementFromPoint(
            pt, pointed.ReleaseAndGetAddressOf())) &&
        IsValidBookmark(pointed)) {
      return pointed;
    }
  }

  // Bookmark folder menu: its own top-level popup window, all views, so the
  // window root is a safe anchor for the subtree `FindAll`. Windows that host
  // web content without `TopContainerView` (undocked DevTools again) must be
  // screened out first, or that `FindAll` crosses the renderer tree. Items
  // are `MenuItemView` (separators share the class but `IsValidBookmark`
  // rejects them).
  if (WindowHostsWebContent(window)) {
    return nullptr;
  }
  return FindBookmarkInAnchor(window_element,
                              session.class_conditions.menu_item_view, pt);
}

}  // namespace

// Resolve tabs through the root window's UIA tree instead of via
// `IUIAutomation::ElementFromPoint`. UIA's documented contract for point
// lookup is mouse-input-equivalence: the provider returned must
// "correspond to the element that would receive mouse input at the
// specified point" (`IRawElementProviderFragmentRoot::ElementProviderFrom-
// Point` on Microsoft Learn). UIAutomationCore therefore routes through
// Win32 hit-testing — `WindowFromPoint`/`ChildWindowFromPointEx` first,
// then the resulting HWND's fragment-root provider — so a child HWND with
// its own provider unconditionally shadows its parent for any point inside
// the child's rect.

// Chromium's `LegacyRenderWidgetHostHWND` (class
// `Chrome_RenderWidgetHostHWND`, see content/browser/renderer_host/
// legacy_render_widget_host_win.h) is a child HWND "the same size as the
// content area" kept for screen-reader and legacy-trackpad-driver compat.
// It covers the tab strip y-range and stays parented under
// `Chrome_WidgetWin_1` even when DevTools is undocked, so
// `ElementFromPoint` over a tab returns a node from its fragment tree
// instead of the `Tab`. Chromium would have to implement
// `IRawElementProviderHwndOverride` upstream to fix this in UIA itself.

// Querying the tab container from the root window via `ElementFromHandle`
// sidesteps HWND routing; the per-tab `PtInRect` inside `BuildTabHitResult`
// still rejects clicks that miss every tab.
std::optional<TabHitResult> FindTabHitResult(POINT pt,
                                             bool need_count,
                                             bool need_close_button) {
  UiaSession* session = GetUiaSession();
  if (!session) {
    return std::nullopt;
  }

  const HWND root = GetChromeRootWindowAt(pt);
  if (!root) {
    return std::nullopt;
  }

  RECT region_rect;
  TabUiCache* ui = GetValidatedTabUi(session, root, &region_rect);
  if (!ui) {
    return std::nullopt;
  }

  // Points outside the tab strip region -- page clicks are the overwhelming
  // majority -- return before any tree search.
  if (!PtInRect(&region_rect, pt)) {
    return std::nullopt;
  }

  return BuildTabHitResult(*session, ui->container, pt, need_count,
                           need_close_button);
}

bool SelectTab(const ComPtr<IUIAutomationElement>& tab) {
  if (!tab) {
    return false;
  }

  ComPtr<IUnknown> pattern;
  HRESULT hr = tab->GetCurrentPattern(UIA_SelectionItemPatternId,
                                      pattern.ReleaseAndGetAddressOf());
  if (FAILED(hr) || !pattern) {
    DebugLog(L"UIA: tab selection item pattern unavailable");
    return false;
  }

  ComPtr<IUIAutomationSelectionItemPattern> selection_item;
  hr = pattern->QueryInterface(
      IID_PPV_ARGS(selection_item.ReleaseAndGetAddressOf()));
  if (FAILED(hr) || !selection_item) {
    DebugLog(L"UIA: tab selection item QueryInterface failed");
    return false;
  }

  BOOL selected = FALSE;
  if (SUCCEEDED(selection_item->get_CurrentIsSelected(&selected)) && selected) {
    return true;
  }

  hr = selection_item->Select();
  if (FAILED(hr)) {
    DebugLog(L"UIA: tab Select failed");
    return false;
  }
  return true;
}

bool SelectTab(const TabHitResult& hit_result) {
  return SelectTab(hit_result.tab);
}

ComPtr<IUIAutomationElement> FindSelectedTab(HWND hwnd) {
  UiaSession* session = GetUiaSession();
  if (!session || !hwnd) {
    return nullptr;
  }

  RECT region_rect;
  TabUiCache* ui = GetValidatedTabUi(session, hwnd, &region_rect);
  if (!ui) {
    return nullptr;
  }

  return FindSelectedTabElement(*session, ui->container);
}

std::optional<int> FindTabCount(HWND hwnd) {
  UiaSession* session = GetUiaSession();
  if (!session) {
    return std::nullopt;
  }

  // The rectangle is unused here; the validated resolve proves the cached
  // container is still alive so the raw count below cannot silently return 0
  // over a dead element.
  RECT region_rect;
  TabUiCache* ui = GetValidatedTabUi(session, hwnd, &region_rect);
  if (!ui) {
    return std::nullopt;
  }

  // Raw view is required: tabs inside a collapsed tab group are hidden from
  // control view but still present in the raw tree, and they must be counted so
  // `keep_tab` does not mistake the last visible tab for the last tab overall.
  // Scoping the raw traversal to a credible tab container keeps it cheap.
  return CountDescendantsByClassRaw(*session, ui->container.element,
                                    GetTabElementClassName(ui->container.kind));
}

// The wheel path used `IUIAutomation::ElementFromPoint`, whose HWND routing
// descends into the renderer accessibility tree whenever the pointer is over
// the page (the same mechanism the bookmark path dropped for issue #270's
// sibling fix in `IsOnBookmark`). With `wheel_tab` on -- the default -- every
// scroll tick over web content paid that walk and switched web-contents
// accessibility on. A rectangle test against the cached tab strip region
// covers the same UI (tabs, new-tab button, grab handle, vertical strip) with
// no per-tick tree access at all.
bool IsOnTabBar(POINT pt) {
  UiaSession* session = GetUiaSession();
  if (!session) {
    return false;
  }

  const HWND root = GetChromeRootWindowAt(pt);
  if (!root) {
    return false;
  }

  RECT region_rect;
  if (!GetValidatedTabUi(session, root, &region_rect)) {
    return false;
  }

  return PtInRect(&region_rect, pt) != FALSE;
}

bool IsOnNewTabButton(POINT pt) {
  UiaSession* session = GetUiaSession();
  if (!session) {
    return false;
  }

  const HWND root = GetChromeRootWindowAt(pt);
  if (!root) {
    return false;
  }

  RECT region_rect;
  TabUiCache* ui = GetValidatedTabUi(session, root, &region_rect);
  if (!ui || !PtInRect(&region_rect, pt)) {
    return false;
  }

  ComPtr<IUIAutomationElementArray> buttons;
  if (ui->region) {
    if (FAILED(ui->region->FindAll(
            TreeScope_Subtree, session->class_conditions.new_tab_button.Get(),
            buttons.ReleaseAndGetAddressOf()))) {
      return false;
    }
  } else if (const auto region = FindRawTabStripRegionAncestor(
                 *session, ui->container.element)) {
    if (FAILED(region->FindAllBuildCache(
            TreeScope_Subtree, session->class_conditions.new_tab_button.Get(),
            session->raw_view_request.Get(),
            buttons.ReleaseAndGetAddressOf()))) {
      return false;
    }
  }

  return FindFirstInArray(buttons,
                          [pt](const ComPtr<IUIAutomationElement>& button) {
                            return ContainsPoint(button, pt);
                          }) != nullptr;
}

bool IsOnBookmark(POINT pt) {
  const UiaSession* session = GetUiaSession();
  if (!session) {
    return false;
  }

  // Climb to the top-level window with `GA_ROOT` before gating and anchoring is
  // needed. On secondary windows/monitors `WindowFromPoint` over a bookmark can
  // return a child window -- the content area's `Chrome_RenderWidgetHostHWND`,
  // or a child whose class is `Chrome_WidgetWin_1` as well. Gating on the bare
  // handle then either rejects the click outright (render-widget host) or
  // anchors the search to the content subtree and misses the bookmark bar on
  // the top-level tree -- the #238 regression from dropping `GA_ROOT`. Web
  // content is still screened out downstream since the search anchors
  // `TopContainerView`, so a real page click lands in no `BookmarkButton` rect.
  const HWND root = GetChromeRootWindowAt(pt);
  if (!root) {
    return false;
  }

  return FindBookmarkCoveringPoint(*session, root, pt) != nullptr;
}

bool IsOnHomeButton(POINT pt) {
  const UiaSession* session = GetUiaSession();
  if (!session) {
    return false;
  }

  const HWND root = GetChromeRootWindowAt(pt);
  if (!root) {
    return false;
  }

  const auto window_element = GetElementFromWindow(*session, root);
  if (!window_element) {
    return false;
  }

  if (const auto top_container = FindShallowDescendantByClasses(
          session->control_view_walker.Get(), window_element,
          {L"TopContainerView"}, /*max_visited=*/256)) {
    ComPtr<IUIAutomationElement> home_button;
    if (SUCCEEDED(top_container->FindFirst(
            TreeScope_Subtree, session->class_conditions.home_button.Get(),
            home_button.ReleaseAndGetAddressOf())) &&
        home_button) {
      return ContainsPoint(home_button, pt);
    }
    return false;
  }

  const HWND point_window = WindowFromPoint(pt);
  if (point_window && IsChromeWindow(point_window)) {
    ComPtr<IUIAutomationElement> pointed;
    if (SUCCEEDED(session->automation->ElementFromPoint(
            pt, pointed.ReleaseAndGetAddressOf())) &&
        HasClassName(pointed, {L"HomeButton"})) {
      return true;
    }
  }
  return false;
}

bool IsOmniboxFocused() {
  // When focus sits in web content the focused HWND is the renderer's
  // `Chrome_RenderWidgetHostHWND` child, and resolving UIA focus there reads
  // renderer nodes -- enough for Chromium to enable web-contents accessibility.
  // The omnibox is a views control on the top-level window, so a Win32 class
  // check screens the typing-in-page case out before any UIA call.
  const HWND focus = GetFocus();
  std::array<wchar_t, 64> focus_class{};
  if (!focus ||
      !GetClassNameW(focus, focus_class.data(),
                     static_cast<int>(focus_class.size())) ||
      std::wstring_view(focus_class.data()) == L"Chrome_RenderWidgetHostHWND") {
    return false;
  }

  const UiaSession* session = GetUiaSession();
  if (!session) {
    return false;
  }

  const auto focused = GetFocusedElement(*session);
  if (!focused) {
    return false;
  }

  return HasClassName(focused, {L"OmniboxViewViews", L"OmniboxResultView"});
}

bool SetOmniboxText(const std::wstring& text) {
  const HWND focus = GetFocus();
  std::array<wchar_t, 64> focus_class{};
  if (!focus ||
      !GetClassNameW(focus, focus_class.data(),
                     static_cast<int>(focus_class.size())) ||
      std::wstring_view(focus_class.data()) == L"Chrome_RenderWidgetHostHWND") {
    return false;
  }

  const UiaSession* session = GetUiaSession();
  if (!session) {
    return false;
  }

  const auto focused = GetFocusedElement(*session);
  if (!focused ||
      !HasClassName(focused, {L"OmniboxViewViews", L"OmniboxResultView"})) {
    return false;
  }

  ComPtr<IUnknown> pattern;
  if (FAILED(focused->GetCurrentPattern(UIA_ValuePatternId,
                                        pattern.ReleaseAndGetAddressOf())) ||
      !pattern) {
    return false;
  }

  ComPtr<IUIAutomationValuePattern> value_pattern;
  if (FAILED(pattern->QueryInterface(
          IID_PPV_ARGS(value_pattern.ReleaseAndGetAddressOf()))) ||
      !value_pattern) {
    return false;
  }

  BSTR bstr = SysAllocStringLen(text.data(), static_cast<UINT>(text.size()));
  if (!bstr) {
    return false;
  }
  const HRESULT hr = value_pattern->SetValue(bstr);
  SysFreeString(bstr);
  return SUCCEEDED(hr);
}

bool IsOnNewTab(HWND hwnd, const std::vector<std::wstring>& extra_tab_names) {
  UiaSession* session = GetUiaSession();
  if (!session) {
    return false;
  }

  RECT region_rect;
  TabUiCache* ui = GetValidatedTabUi(session, hwnd, &region_rect);
  if (!ui) {
    return false;
  }

  const auto selected_tab = FindSelectedTabElement(*session, ui->container);
  if (!selected_tab) {
    return false;
  }

  const auto selected_name =
      GetStringProperty(selected_tab, UIA_NamePropertyId);
  if (!selected_name) {
    return false;
  }

  const auto std_name = GetNewTabButtonName(*session, *ui);
  if (std_name && selected_name->contains(*std_name)) {
    return true;
  }

  for (size_t i = 0; i < extra_tab_names.size(); ++i) {
    if (!extra_tab_names[i].empty() &&
        selected_name->contains(extra_tab_names[i])) {
      return true;
    }
  }

  return false;
}

std::optional<BookmarkAnchorRect> FindBookmarkButtonAnchor(HWND hwnd,
                                                           int anchor_mode) {
  if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) || !IsWindowVisible(hwnd)) {
    return std::nullopt;
  }

  const UiaSession* session = GetUiaSession();
  if (!session) {
    return std::nullopt;
  }

  const auto window_element = GetElementFromWindow(*session, hwnd);
  if (!window_element) {
    return std::nullopt;
  }

  const auto top_container = FindShallowDescendantByClasses(
      session->control_view_walker.Get(), window_element,
      {L"TopContainerView"}, /*max_visited=*/256);
  if (!top_container) {
    return std::nullopt;
  }

  ComPtr<IUIAutomationElement> target;
  if (anchor_mode == 0 || anchor_mode == 3) {
    target = FindShallowDescendantByClasses(
        session->control_view_walker.Get(), top_container,
        {L"LocationBarView"}, /*max_visited=*/128);
    if (!target) {
      target = FindShallowDescendantByClasses(
          session->control_view_walker.Get(), top_container,
          {L"ToolbarView"}, /*max_visited=*/64);
    }
  } else if (anchor_mode == 1) {
    target = FindShallowDescendantByClasses(
        session->control_view_walker.Get(), top_container,
        {L"ToolbarView"}, /*max_visited=*/64);
  } else {
    target = FindShallowDescendantByClasses(
        session->control_view_walker.Get(), window_element,
        {L"HorizontalTabStripRegionViewOld", L"VerticalTabStripRegionView"},
        /*max_visited=*/256);
    if (!target) {
      target = top_container;
    }
  }

  if (!target) {
    return std::nullopt;
  }

  RECT rect{};
  if (FAILED(target->get_CurrentBoundingRectangle(&rect)) ||
      IsRectEmpty(&rect)) {
    return std::nullopt;
  }

  BookmarkAnchorRect out{rect, true, 0, false};
  if (anchor_mode == 0 && session->control_view_walker) {
    ComPtr<IUIAutomationElement> prev;
    if (SUCCEEDED(session->control_view_walker->GetPreviousSiblingElement(
            target.Get(), prev.ReleaseAndGetAddressOf())) &&
        prev) {
      RECT prev_rc{};
      if (SUCCEEDED(prev->get_CurrentBoundingRectangle(&prev_rc)) &&
          !IsRectEmpty(&prev_rc) && prev_rc.right <= rect.left &&
          rect.left - prev_rc.right < 120) {
        out.gap_left = prev_rc.right;
        out.has_gap_left = true;
      }
    }
  }
  return out;
}

bool IsChromeWindowFullscreen(HWND hwnd) {
  return hwnd && IsWindowFullScreen(hwnd);
}

std::optional<TopBarMetrics> GetChromeTopBarMetrics(HWND hwnd) {
  if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) || !IsWindowVisible(hwnd)) {
    return std::nullopt;
  }

  RECT win_rc{};
  if (!GetWindowRect(hwnd, &win_rc) || IsRectEmpty(&win_rc)) {
    return std::nullopt;
  }

  RECT frame_rc = win_rc;
  RECT dwm_rc{};
  if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                      &dwm_rc, sizeof(dwm_rc))) &&
      !IsRectEmpty(&dwm_rc)) {
    frame_rc = dwm_rc;
  }

  const UiaSession* session = GetUiaSession();
  if (!session) {
    return std::nullopt;
  }

  const auto window_element = GetElementFromWindow(*session, hwnd);
  if (!window_element) {
    return std::nullopt;
  }

  auto top_container = FindShallowDescendantByClasses(
      session->control_view_walker.Get(), window_element,
      {L"TopContainerView"}, /*max_visited=*/256);
  if (!top_container) {
    top_container = FindShallowDescendantByClasses(
        session->control_view_walker.Get(), window_element,
        {L"ToolbarView"}, /*max_visited=*/256);
  }
  if (!top_container) {
    return std::nullopt;
  }

  RECT top_rc{};
  if (FAILED(top_container->get_CurrentBoundingRectangle(&top_rc)) ||
      IsRectEmpty(&top_rc)) {
    return std::nullopt;
  }

  const int visible_top_height =
      static_cast<int>(top_rc.bottom - frame_rc.top);
  if (visible_top_height <= 0) {
    return std::nullopt;
  }

  return TopBarMetrics{top_rc, win_rc, frame_rc, visible_top_height};
}

std::optional<std::wstring> GetOmniboxText(HWND hwnd) {
  if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
    return std::nullopt;
  }

  const UiaSession* session = GetUiaSession();
  if (!session) {
    return std::nullopt;
  }

  const auto window_element = GetElementFromWindow(*session, hwnd);
  if (!window_element) {
    return std::nullopt;
  }

  const auto top_container = FindShallowDescendantByClasses(
      session->control_view_walker.Get(), window_element,
      {L"TopContainerView"}, /*max_visited=*/256);
  if (!top_container) {
    return std::nullopt;
  }

  const auto omnibox = FindShallowDescendantByClasses(
      session->control_view_walker.Get(), top_container,
      {L"OmniboxViewViews"}, /*max_visited=*/160);
  if (!omnibox) {
    return std::nullopt;
  }

  ComPtr<IUnknown> pattern;
  if (FAILED(omnibox->GetCurrentPattern(UIA_ValuePatternId,
                                        pattern.ReleaseAndGetAddressOf())) ||
      !pattern) {
    return std::nullopt;
  }

  ComPtr<IUIAutomationValuePattern> value_pattern;
  if (FAILED(pattern->QueryInterface(
          IID_PPV_ARGS(value_pattern.ReleaseAndGetAddressOf()))) ||
      !value_pattern) {
    return std::nullopt;
  }

  ScopedBstr val;
  if (FAILED(value_pattern->get_CurrentValue(val.Receive())) || !val) {
    return std::nullopt;
  }
  return std::wstring(val.Get(), val.Length());
}

namespace {

bool ContainsAsciiCaseInsensitive(std::wstring_view haystack,
                                  std::wstring_view needle) {
  if (needle.empty() || haystack.size() < needle.size()) {
    return false;
  }
  const auto to_lower = [](wchar_t ch) -> wchar_t {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + (L'a' - L'A'))
                                      : ch;
  };
  for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    bool match = true;
    for (size_t j = 0; j < needle.size(); ++j) {
      if (to_lower(haystack[i + j]) != to_lower(needle[j])) {
        match = false;
        break;
      }
    }
    if (match) {
      return true;
    }
  }
  return false;
}

bool MatchesAnyMediaClassToken(std::wstring_view text) {
  if (text.empty()) {
    return false;
  }
  static constexpr std::wstring_view kTokens[] = {
      L"video",           L"player",          L"xgplayer",
      L"bpx-player",      L"bilibili-player", L"movie_player",
      L"dplayer",         L"artplayer",       L"plyr",
      L"jwplayer",        L"video-js",        L"vjs-",
      L"ckplayer",        L"txp_",            L"danmaku",
      L"html5-video",     L"live-player",     L"vod-player",
      L"lightbox",        L"fancybox",        L"photoswipe",
      L"pswp",            L"image-viewer",    L"img-viewer",
      L"photo-viewer",    L"media-viewer",    L"image-preview",
      L"img-preview",     L"viewer-container", L"viewer-canvas",
      L"lg-outer",        L"carousel",        L"swiper",
      L"image-container", L"img-container",   L"video-container",
      L"media-container", L"zoom-container",
  };
  for (const auto token : kTokens) {
    if (ContainsAsciiCaseInsensitive(text, token)) {
      return true;
    }
  }
  return false;
}

bool RectContainsPointWithMargin(const RECT& rc, POINT pt, int margin) {
  return rc.right > rc.left && rc.bottom > rc.top &&
         pt.x >= rc.left - margin && pt.x <= rc.right + margin &&
         pt.y >= rc.top - margin && pt.y <= rc.bottom + margin;
}

bool IsLargeMediaRect(const RECT& rc) {
  const long long w = static_cast<long long>(rc.right) - rc.left;
  const long long h = static_cast<long long>(rc.bottom) - rc.top;
  if (w <= 0 || h <= 0) {
    return false;
  }
  return (w >= 200 && h >= 140) || (w >= 320 && h >= 100) ||
         (h >= 320 && w >= 100);
}

bool GetElementRect(const ComPtr<IUIAutomationElement>& element,
                    RECT* out_rc) {
  if (!element || !out_rc) {
    return false;
  }
  RECT rc{};
  if (FAILED(element->get_CurrentBoundingRectangle(&rc)) ||
      rc.right <= rc.left || rc.bottom <= rc.top) {
    return false;
  }
  *out_rc = rc;
  return true;
}

bool MatchesStrongMediaName(std::wstring_view text) {
  if (text.empty()) {
    return false;
  }
  static constexpr std::wstring_view kStrongPhrases[] = {
      L"video player",
      L"html5 video",
      L"picture-in-picture",
      L"youtube video",
      L"bilibili-player",
      L"movie_player",
      L"\u89c6\u9891\u64ad\u653e\u5668",  // 视频播放器
      L"\u56fe\u7247\u67e5\u770b\u5668",  // 图片查看器
      L"\u56fe\u7247\u9884\u89c8",        // 图片预览
      L"\u7f51\u9875\u5168\u5c4f",        // 网页全屏
      L"\u753b\u4e2d\u753b",              // 画中画
      L"\u5bbd\u5c4f\u6a21\u5f0f",        // 宽屏模式
      L"\u5267\u573a\u6a21\u5f0f",        // 剧场模式
      L"\u5f39\u5e55",                    // 弹幕
  };
  for (const auto phrase : kStrongPhrases) {
    if (ContainsAsciiCaseInsensitive(text, phrase)) {
      return true;
    }
  }
  return false;
}

bool IsDirectMediaElement(const ComPtr<IUIAutomationElement>& element,
                          CONTROLTYPEID ctype,
                          const RECT& rc,
                          bool check_name) {
  if (!element) {
    return false;
  }

  if (ctype == UIA_SliderControlTypeId) {
    return true;
  }

  if (ctype == UIA_ImageControlTypeId && IsLargeMediaRect(rc)) {
    return true;
  }

  if (const auto class_name =
          GetStringProperty(element, UIA_ClassNamePropertyId)) {
    if (MatchesAnyMediaClassToken(*class_name)) {
      return true;
    }
  }

  if (const auto auto_id =
          GetStringProperty(element, UIA_AutomationIdPropertyId)) {
    if (MatchesAnyMediaClassToken(*auto_id)) {
      return true;
    }
  }

  if (const auto aria_role =
          GetStringProperty(element, UIA_AriaRolePropertyId)) {
    if (ContainsAsciiCaseInsensitive(*aria_role, L"application") ||
        ContainsAsciiCaseInsensitive(*aria_role, L"video") ||
        ContainsAsciiCaseInsensitive(*aria_role, L"slider") ||
        (ContainsAsciiCaseInsensitive(*aria_role, L"img") &&
         IsLargeMediaRect(rc))) {
      return true;
    }
  }

  if (const auto aria_props =
          GetStringProperty(element, UIA_AriaPropertiesPropertyId)) {
    if (ContainsAsciiCaseInsensitive(*aria_props, L"video") ||
        ContainsAsciiCaseInsensitive(*aria_props, L"player") ||
        aria_props->contains(L"\u89c6\u9891") ||
        aria_props->contains(L"\u64ad\u653e\u5668")) {
      return true;
    }
  }

  if (const auto localized_type =
          GetStringProperty(element, UIA_LocalizedControlTypePropertyId)) {
    if (ContainsAsciiCaseInsensitive(*localized_type, L"video") ||
        ContainsAsciiCaseInsensitive(*localized_type, L"audio") ||
        localized_type->contains(L"\u89c6\u9891") ||
        localized_type->contains(L"\u64ad\u653e\u5668") ||
        localized_type->contains(L"\u5a92\u4f53")) {
      return true;
    }
    if ((ContainsAsciiCaseInsensitive(*localized_type, L"image") ||
         ContainsAsciiCaseInsensitive(*localized_type, L"graphic") ||
         localized_type->contains(L"\u56fe\u50cf") ||
         localized_type->contains(L"\u56fe\u7247")) &&
        IsLargeMediaRect(rc)) {
      return true;
    }
  }

  if (check_name) {
    for (const PROPERTYID prop :
         {UIA_NamePropertyId, UIA_HelpTextPropertyId,
          UIA_FullDescriptionPropertyId}) {
      if (const auto text = GetStringProperty(element, prop)) {
        if (MatchesStrongMediaName(*text)) {
          return true;
        }
      }
    }
  }

  return false;
}

void AccumulateControlSignals(std::wstring_view text,
                              unsigned int* video_signals,
                              unsigned int* image_signals) {
  if (text.empty() || text.size() > 28) {
    return;
  }

  // Bit 0: Play / Pause / Replay controls.
  if (ContainsAsciiCaseInsensitive(text, L"play") ||
      ContainsAsciiCaseInsensitive(text, L"pause") ||
      ContainsAsciiCaseInsensitive(text, L"replay") ||
      text.contains(L"\u64ad\u653e") ||  // 播放
      text.contains(L"\u6682\u505c") ||  // 暂停
      text.contains(L"\u91cd\u64ad")) {  // 重播
    *video_signals |= (1u << 0);
  }

  // Bit 1: Mute / Volume controls.
  if (ContainsAsciiCaseInsensitive(text, L"mute") ||
      ContainsAsciiCaseInsensitive(text, L"volume") ||
      text.contains(L"\u9759\u97f3") ||  // 静音
      text.contains(L"\u97f3\u91cf")) {  // 音量
    *video_signals |= (1u << 1);
  }

  // Bit 2: Fullscreen / Picture-in-Picture / Theater / Clear-screen controls.
  if (ContainsAsciiCaseInsensitive(text, L"fullscreen") ||
      ContainsAsciiCaseInsensitive(text, L"full screen") ||
      ContainsAsciiCaseInsensitive(text, L"picture-in-picture") ||
      ContainsAsciiCaseInsensitive(text, L"theater") ||
      ContainsAsciiCaseInsensitive(text, L"miniplayer") ||
      text.contains(L"\u5168\u5c4f") ||        // 全屏
      text.contains(L"\u753b\u4e2d\u753b") ||  // 画中画
      text.contains(L"\u5bbd\u5c4f") ||        // 宽屏
      text.contains(L"\u5267\u573a") ||        // 剧场
      text.contains(L"\u6e05\u5c4f") ||        // 清屏
      text.contains(L"\u5c0f\u7a97")) {        // 小窗
    *video_signals |= (1u << 2);
  }

  // Bit 3: Playback speed / Quality / Danmaku / Subtitles / Autoplay.
  if (ContainsAsciiCaseInsensitive(text, L"subtitles") ||
      ContainsAsciiCaseInsensitive(text, L"captions") ||
      ContainsAsciiCaseInsensitive(text, L"playback speed") ||
      ContainsAsciiCaseInsensitive(text, L"quality") ||
      text.contains(L"\u500d\u901f") ||        // 倍速
      text.contains(L"\u6e05\u6670\u5ea6") ||  // 清晰度
      text.contains(L"\u753b\u8d28") ||        // 画质
      text.contains(L"\u5f39\u5e55") ||        // 弹幕
      text.contains(L"\u539f\u753b") ||        // 原画
      text.contains(L"\u8d85\u6e05") ||        // 超清
      text.contains(L"\u84dd\u5149") ||        // 蓝光
      text.contains(L"\u5b57\u5e55") ||        // 字幕
      text.contains(L"\u8fde\u64ad")) {        // 连播
    *video_signals |= (1u << 3);
  }

  // Image viewer toolbar signals.
  if (ContainsAsciiCaseInsensitive(text, L"zoom in") ||
      text.contains(L"\u653e\u5927")) {  // 放大
    *image_signals |= (1u << 0);
  }
  if (ContainsAsciiCaseInsensitive(text, L"zoom out") ||
      text.contains(L"\u7f29\u5c0f")) {  // 缩小
    *image_signals |= (1u << 1);
  }
  if (ContainsAsciiCaseInsensitive(text, L"rotate") ||
      text.contains(L"\u65cb\u8f6c")) {  // 旋转
    *image_signals |= (1u << 2);
  }
  if (ContainsAsciiCaseInsensitive(text, L"original size") ||
      ContainsAsciiCaseInsensitive(text, L"1:1") ||
      text.contains(L"\u539f\u56fe") ||            // 原图
      text.contains(L"\u539f\u59cb\u5c3a\u5bf8")) {  // 原始尺寸
    *image_signals |= (1u << 3);
  }
}

bool SubtreeIndicatesMediaContainer(
    const UiaSession& session,
    const ComPtr<IUIAutomationElement>& root,
    POINT screen_pt,
    bool allow_control_fingerprint) {
  if (!root || !session.raw_view_walker) {
    return false;
  }

  struct QueueItem {
    ComPtr<IUIAutomationElement> elem;
    int depth;
  };
  std::vector<QueueItem> queue;
  queue.reserve(96);
  queue.push_back({root, 0});

  unsigned int video_signals = 0;
  unsigned int image_signals = 0;
  int visited = 0;
  constexpr int kMaxVisited = 220;
  constexpr int kMaxDepth = 9;

  for (size_t idx = 0; idx < queue.size() && visited < kMaxVisited; ++idx) {
    const auto elem = queue[idx].elem;
    const int depth = queue[idx].depth;

    if (depth > 0) {
      ++visited;
      CONTROLTYPEID ctype = 0;
      (void)elem->get_CurrentControlType(&ctype);
      RECT rc{};
      const bool has_rc = GetElementRect(elem, &rc);
      const bool covers_pt =
          has_rc && RectContainsPointWithMargin(rc, screen_pt, 4);

      if (covers_pt && IsDirectMediaElement(elem, ctype, rc,
                                            /*check_name=*/true)) {
        return true;
      }

      if (allow_control_fingerprint) {
        if (ctype == UIA_SliderControlTypeId) {
          video_signals |= (1u << 4);
        } else if (const auto aria_role =
                       GetStringProperty(elem, UIA_AriaRolePropertyId);
                   aria_role &&
                   ContainsAsciiCaseInsensitive(*aria_role, L"slider")) {
          video_signals |= (1u << 4);
        }

        // Ignore hyperlinks so article/recommendation titles don't trigger.
        if (ctype != UIA_HyperlinkControlTypeId) {
          for (const PROPERTYID prop :
               {UIA_NamePropertyId, UIA_HelpTextPropertyId,
                UIA_FullDescriptionPropertyId}) {
            if (const auto text = GetStringProperty(elem, prop)) {
              if (covers_pt && MatchesStrongMediaName(*text)) {
                return true;
              }
              AccumulateControlSignals(*text, &video_signals, &image_signals);
            }
          }
        }

        if (std::popcount(video_signals) >= 2 ||
            std::popcount(image_signals) >= 2) {
          return true;
        }
      }
    }

    if (depth >= kMaxDepth) {
      continue;
    }

    ComPtr<IUIAutomationElement> child;
    if (FAILED(session.raw_view_walker->GetFirstChildElement(
            elem.Get(), child.ReleaseAndGetAddressOf()))) {
      continue;
    }
    int siblings = 0;
    while (child && siblings < 48 &&
           queue.size() < static_cast<size_t>(kMaxVisited * 2)) {
      queue.push_back({child, depth + 1});
      ComPtr<IUIAutomationElement> next;
      if (FAILED(session.raw_view_walker->GetNextSiblingElement(
              child.Get(), next.ReleaseAndGetAddressOf()))) {
        break;
      }
      child = std::move(next);
      ++siblings;
    }
  }

  return false;
}

std::optional<bool> CheckVerticalScrollAtTop(
    const ComPtr<IUIAutomationElement>& element) {
  if (!element) {
    return std::nullopt;
  }
  ComPtr<IUnknown> pat;
  if (FAILED(element->GetCurrentPattern(UIA_ScrollPatternId,
                                        pat.ReleaseAndGetAddressOf())) ||
      !pat) {
    return std::nullopt;
  }
  ComPtr<IUIAutomationScrollPattern> scroll;
  if (FAILED(pat->QueryInterface(
          IID_PPV_ARGS(scroll.ReleaseAndGetAddressOf()))) ||
      !scroll) {
    return std::nullopt;
  }
  BOOL vert_scrollable = FALSE;
  double vert_pct = -1.0;
  if (SUCCEEDED(scroll->get_CurrentVerticallyScrollable(&vert_scrollable)) &&
      vert_scrollable) {
    if (SUCCEEDED(scroll->get_CurrentVerticalScrollPercent(&vert_pct))) {
      return vert_pct >= 0.0 && vert_pct <= 0.5;
    }
  }
  return std::nullopt;
}

}  // namespace

WebPageWheelState CheckWebPageWheelState(HWND hwnd, POINT screen_pt) {
  if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) {
    return WebPageWheelState::kUnknown;
  }

  const UiaSession* session = GetUiaSession();
  if (!session || !session->automation || !session->raw_view_walker) {
    return WebPageWheelState::kUnknown;
  }

  ComPtr<IUIAutomationElement> start;
  if (FAILED(session->automation->ElementFromPoint(
          screen_pt, start.ReleaseAndGetAddressOf())) ||
      !start) {
    return WebPageWheelState::kUnknown;
  }

  const DWORD target_pid = GetCurrentProcessId();
  struct AncestorNode {
    ComPtr<IUIAutomationElement> elem;
    CONTROLTYPEID ctype = 0;
    RECT rc{};
    bool has_rc = false;
  };
  std::vector<AncestorNode> chain;
  chain.reserve(32);

  int main_doc_idx = -1;
  ComPtr<IUIAutomationElement> cur = std::move(start);
  for (int depth = 0; depth < 32 && cur; ++depth) {
    int pid = 0;
    if (SUCCEEDED(cur->get_CurrentProcessId(&pid)) &&
        static_cast<DWORD>(pid) != target_pid) {
      break;
    }

    if (HasClassName(cur, {L"BrowserView", L"RootView", L"Chrome_WidgetWin_1",
                           L"Chrome_RenderWidgetHostHWND"})) {
      break;
    }

    AncestorNode node;
    node.elem = cur;
    (void)cur->get_CurrentControlType(&node.ctype);
    node.has_rc = GetElementRect(cur, &node.rc);
    if (node.ctype == UIA_DocumentControlTypeId) {
      main_doc_idx = static_cast<int>(chain.size());
    }
    chain.push_back(std::move(node));

    ComPtr<IUIAutomationElement> parent;
    if (FAILED(session->raw_view_walker->GetParentElement(
            cur.Get(), parent.ReleaseAndGetAddressOf()))) {
      break;
    }
    cur = std::move(parent);
  }

  if (main_doc_idx < 0) {
    return WebPageWheelState::kUnknown;
  }

  // Layer 1: Direct inspection of every element below the main Document
  // (including embedded iframe Documents). Never match Name on the outer
  // main Document itself, since a video page's title would otherwise match
  // even when scrolling in the comments section below the video.
  for (int i = 0; i < main_doc_idx; ++i) {
    if (IsDirectMediaElement(chain[i].elem, chain[i].ctype, chain[i].rc,
                             /*check_name=*/true)) {
      return WebPageWheelState::kInMediaContainer;
    }
  }

  // Determine viewport height from the main Document (fallback to client rect).
  long viewport_h = 0;
  if (chain[main_doc_idx].has_rc) {
    viewport_h = chain[main_doc_idx].rc.bottom - chain[main_doc_idx].rc.top;
  }
  if (viewport_h <= 0) {
    RECT client_rc{};
    if (GetClientRect(hwnd, &client_rc)) {
      viewport_h = client_rc.bottom - client_rc.top;
    }
  }
  const long max_container_h =
      viewport_h > 0 ? std::max(viewport_h * 5 / 4, viewport_h + 160) : 1400;

  // Check whether the main Document itself is vertically scrollable.
  const auto doc_scroll_top =
      CheckVerticalScrollAtTop(chain[main_doc_idx].elem);

  // Layer 2: Candidate container subtree fingerprinting (catches transparent
  // click/danmaku overlays, sibling <video>/<img> elements, and custom player
  // control bars on Bilibili, Douyin, YouTube, etc.).
  // Collect all viewport-bounded containers containing screen_pt, then probe
  // the innermost, middle (if any), and outermost ones so we always reach the
  // full player wrapper that encloses both <video> and its control bar.
  std::vector<int> all_candidates;
  all_candidates.reserve(8);
  for (int i = 0; i < main_doc_idx; ++i) {
    if (!chain[i].has_rc) {
      continue;
    }
    const RECT& rc = chain[i].rc;
    const long w = rc.right - rc.left;
    const long h = rc.bottom - rc.top;
    if (w < 200 || h < 120 || h > max_container_h ||
        !RectContainsPointWithMargin(rc, screen_pt, 4)) {
      continue;
    }
    if (!all_candidates.empty()) {
      const RECT& prev = chain[all_candidates.back()].rc;
      const long dw = std::abs((rc.right - rc.left) - (prev.right - prev.left));
      const long dh = std::abs((rc.bottom - rc.top) - (prev.bottom - prev.top));
      if (dw <= 12 && dh <= 12) {
        all_candidates.back() = i;
        continue;
      }
    }
    all_candidates.push_back(i);
  }

  std::vector<int> candidates;
  if (!all_candidates.empty()) {
    candidates.push_back(all_candidates.front());
    if (all_candidates.size() >= 3) {
      candidates.push_back(all_candidates[all_candidates.size() / 2]);
    }
    if (all_candidates.size() >= 2) {
      candidates.push_back(all_candidates.back());
    }
  }

  for (const int idx : candidates) {
    if (SubtreeIndicatesMediaContainer(*session, chain[idx].elem, screen_pt,
                                       /*allow_control_fingerprint=*/true)) {
      return WebPageWheelState::kInMediaContainer;
    }
  }

  // If ElementFromPoint landed directly on the main Document, or the page is
  // a non-scrollable full-viewport media page (e.g. Douyin / standalone
  // video or image tab), scan the main Document subtree as well.
  if (main_doc_idx == 0 || !doc_scroll_top.has_value()) {
    const bool non_scrollable_page = !doc_scroll_top.has_value();
    if (SubtreeIndicatesMediaContainer(
            *session, chain[main_doc_idx].elem, screen_pt,
            /*allow_control_fingerprint=*/non_scrollable_page)) {
      return WebPageWheelState::kInMediaContainer;
    }
  }

  // Layer 3: Determine scroll-top status only AFTER confirming the pointer is
  // not inside a video/image container.
  for (int i = 0; i < main_doc_idx; ++i) {
    if (const auto at_top = CheckVerticalScrollAtTop(chain[i].elem);
        at_top.has_value()) {
      return *at_top ? WebPageWheelState::kAtTop : WebPageWheelState::kNotAtTop;
    }
  }
  if (doc_scroll_top.has_value()) {
    return *doc_scroll_top ? WebPageWheelState::kAtTop
                           : WebPageWheelState::kNotAtTop;
  }

  // Non-scrollable document: only treat as "at top" if its UIA subtree has
  // actually materialized (has at least one child); otherwise return kUnknown
  // so a lazily-initializing accessibility tree never false-triggers.
  ComPtr<IUIAutomationElement> first_child;
  if (SUCCEEDED(session->raw_view_walker->GetFirstChildElement(
          chain[main_doc_idx].elem.Get(),
          first_child.ReleaseAndGetAddressOf())) &&
      first_child) {
    return WebPageWheelState::kAtTop;
  }
  return WebPageWheelState::kUnknown;
}
