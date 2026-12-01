// ==WindhawkMod==
// @id              hide-media-in-control-center
// @name            Hide Media & Volume in Control Center
// @description     Hides media controls and volume/mixer from Control Center / Quick Settings.
// @version         1.0
// @author          beuuno & Grok
// @include         ShellHost.exe
// @architecture    x86-64
// @compilerOptions -lole32 -loleaut32 -lruntimeobject
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Hide Media & Volume in Control Center

Opções disponíveis:

- **Hide media panel** → esconde o player de mídia
- **Hide volume / mixer** → esconde a barra de volume + botão do mixer
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- hideMedia: true
  $name: Hide media panel
  $description: Hide the Media Transport Controls

- hideVolume: true
  $name: Hide volume / mixer
  $description: Hide the volume slider and mixer button
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <memory>
#include <optional>
#include <windhawk_utils.h>

#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Markup.h>

using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::UI::Xaml::Controls;
using namespace winrt::Windows::UI::Xaml::Media;

namespace {

std::atomic<bool> g_unloading{false};
std::atomic<bool> g_hideMedia{true};
std::atomic<bool> g_hideVolume{true};
std::atomic<bool> g_hooked{false};

struct SavedProperty {
    winrt::weak_ref<DependencyObject> object;
    DependencyProperty property;
    winrt::Windows::Foundation::IInspectable value;

    SavedProperty(DependencyObject const& target, DependencyProperty const& dp)
        : object(winrt::make_weak(target)),
          property(dp),
          value(target.ReadLocalValue(dp)) {}

    void Restore() const {
        if (auto target = object.get()) {
            if (value == DependencyProperty::UnsetValue())
                target.ClearValue(property);
            else
                target.SetValue(property, value);
        }
    }
};

struct State {
    winrt::weak_ref<FrameworkElement> media;
    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
    winrt::event_token loaded{};
    std::vector<SavedProperty> saved;
    bool applied = false;
    int volumeRetryCount = 0;
};

std::mutex g_mutex;
std::optional<std::vector<std::shared_ptr<State>>> g_states;

using Activate_t = HRESULT(WINAPI*)(void*, void**);
Activate_t Activate_Original = nullptr;

using Showing_t = HRESULT(WINAPI*)(void*);
Showing_t Showing_Original = nullptr;

decltype(&LoadLibraryExW) LoadLibraryExW_Original = nullptr;

UINT_PTR g_retryTimer = 0;
int g_retryCount = 0;
constexpr int MAX_RETRIES = 8;
constexpr int RETRY_INTERVAL_MS = 1500;

void RevokeLoaded(std::shared_ptr<State> const& state, FrameworkElement const& media) {
    if (state->loaded.value) {
        try { media.Loaded(state->loaded); } catch (...) {}
        state->loaded = {};
    }
}

FrameworkElement FindSlidersGroup(DependencyObject const& root, unsigned depth = 0) {
    if (!root || depth > 45) return nullptr;
    if (auto element = root.try_as<FrameworkElement>()) {
        if (element.Name() == L"SlidersGroup")
            return element;
    }
    int count = VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < count; ++i) {
        if (auto found = FindSlidersGroup(VisualTreeHelper::GetChild(root, i), depth + 1))
            return found;
    }
    return nullptr;
}

void ApplyHide(std::shared_ptr<State> const& state) noexcept {
    if (g_unloading)
        return;

    try {
        auto media = state->media.get();
        if (!media)
            return;

        DependencyObject root = media;
        for (;;) {
            auto parent = VisualTreeHelper::GetParent(root);
            if (!parent) {
                if (auto fe = root.try_as<FrameworkElement>())
                    parent = fe.Parent();
            }
            if (!parent) break;
            root = parent;
        }

        // Media (só aplica uma vez)
        if (g_hideMedia && !state->applied && media.Visibility() != Visibility::Collapsed) {
            state->saved.emplace_back(media, UIElement::VisibilityProperty());
            media.Visibility(Visibility::Collapsed);
        }

        // Volume / Mixer (com retry)
        bool volumeHidden = false;
        if (g_hideVolume) {
            if (auto sliders = FindSlidersGroup(root)) {
                if (sliders.Visibility() != Visibility::Collapsed) {
                    state->saved.emplace_back(sliders, UIElement::VisibilityProperty());
                    sliders.Visibility(Visibility::Collapsed);
                    Wh_Log(L"Volume / Mixer hidden");
                }
                volumeHidden = true;
            }
        } else {
            volumeHidden = true;
        }

        if (volumeHidden || state->volumeRetryCount >= MAX_RETRIES) {
            state->applied = true;
            RevokeLoaded(state, media);
            Wh_Log(L"ApplyHide finished");
        } else {
            // Ainda não encontrou o SlidersGroup → agenda mais uma tentativa
            state->volumeRetryCount++;
            std::weak_ptr<State> weak = state;

            if (state->dispatcher) {
                state->dispatcher.RunAsync(
                    winrt::Windows::UI::Core::CoreDispatcherPriority::Low,
                    [weak]() {
                        if (auto s = weak.lock()) {
                            // Pequeno delay via outro RunAsync aninhado
                            s->dispatcher.RunAsync(
                                winrt::Windows::UI::Core::CoreDispatcherPriority::Low,
                                [weak]() {
                                    if (auto s2 = weak.lock())
                                        ApplyHide(s2);
                                });
                        }
                    });
            }
        }
    } catch (...) {
        Wh_Log(L"ApplyHide failed: %08X", winrt::to_hresult().value);
        for (auto it = state->saved.rbegin(); it != state->saved.rend(); ++it) {
            try { it->Restore(); } catch (...) {}
        }
        state->saved.clear();
        state->applied = false;
    }
}

std::shared_ptr<State> Observe(FrameworkElement const& element) {
    if (!element || g_unloading)
        return {};

    {
        std::lock_guard lock(g_mutex);
        if (g_states) {
            std::erase_if(*g_states, [](auto const& s) {
                return !s->media.get();
            });
            for (auto const& s : *g_states) {
                if (s->media.get() == element)
                    return s;
            }
        }
    }

    auto state = std::make_shared<State>();
    state->media = winrt::make_weak(element);
    state->dispatcher = element.Dispatcher();

    std::weak_ptr<State> weak = state;
    state->loaded = element.Loaded([weak](auto&&, auto&&) {
        if (auto s = weak.lock())
            ApplyHide(s);
    });

    {
        std::lock_guard lock(g_mutex);
        if (!g_unloading) {
            if (!g_states) g_states.emplace();
            g_states->push_back(state);
        } else {
            element.Loaded(state->loaded);
        }
    }

    ApplyHide(state);
    return state;
}

HRESULT WINAPI Activate_Hook(void* type, void** result) {
    auto hr = Activate_Original(type, result);
    if (FAILED(hr) || !result || !*result || g_unloading)
        return hr;

    try {
        winrt::Windows::Foundation::IInspectable obj{nullptr};
        winrt::copy_from_abi(obj, *result);
        auto element = obj.try_as<FrameworkElement>();
        if (element && winrt::get_class_name(element) == L"ControlCenter.MediaTransportControls") {
            Observe(element);
        }
    } catch (...) {}

    return hr;
}

HRESULT WINAPI Showing_Hook(void* self) {
    auto hr = Showing_Original(self);
    if (FAILED(hr) || g_unloading)
        return hr;

    try {
        winrt::Windows::Foundation::IInspectable obj{nullptr};
        winrt::copy_from_abi(obj, self);
        auto element = obj.try_as<FrameworkElement>();
        if (element) {
            if (auto state = Observe(element))
                ApplyHide(state);
        }
    } catch (...) {}

    return hr;
}

bool HookShowing(HMODULE module) {
    WindhawkUtils::SYMBOL_HOOK hooks[] = {
        {
            {L"public: virtual int __cdecl winrt::impl::produce<"
             L"struct winrt::ControlCenter::implementation::MediaTransportControls,"
             L"struct winrt::ControlCenter::IMediaTransportControls>::OnShowing(void)"},
            &Showing_Original,
            Showing_Hook
        }
    };
    return WindhawkUtils::HookSymbols(module, hooks, ARRAYSIZE(hooks));
}

bool TryHookControlCenter(bool applyHooks) {
    if (g_hooked || g_unloading)
        return g_hooked;

    HMODULE module = GetModuleHandleW(L"ControlCenter.dll");
    if (!module) return false;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool success = false;

    try {
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE)
            winrt::throw_hresult(hr);

        auto factoryFn = reinterpret_cast<HRESULT(WINAPI*)(void*, void**)>(
            GetProcAddress(module, "DllGetActivationFactory"));
        if (!factoryFn) winrt::throw_hresult(E_NOINTERFACE);

        winrt::hstring className = L"ControlCenter.XamlMetaDataProvider";
        winrt::Windows::Foundation::IActivationFactory factory{nullptr};
        winrt::check_hresult(factoryFn(winrt::get_abi(className), winrt::put_abi(factory)));

        auto provider = factory.ActivateInstance<winrt::Windows::Foundation::IInspectable>()
                            .as<winrt::Windows::UI::Xaml::Markup::IXamlMetadataProvider>();

        auto type = provider.GetXamlType(L"ControlCenter.MediaTransportControls");
        if (!type || !type.IsConstructible())
            winrt::throw_hresult(E_NOINTERFACE);

        void** vtable = *reinterpret_cast<void***>(winrt::get_abi(type));
        void* activateTarget = vtable[18];

        if (!Wh_SetFunctionHook(activateTarget,
                                reinterpret_cast<void*>(Activate_Hook),
                                reinterpret_cast<void**>(&Activate_Original))) {
            winrt::throw_hresult(E_FAIL);
        }

        HookShowing(module);

        if (applyHooks && !Wh_ApplyHookOperations())
            winrt::throw_hresult(E_FAIL);

        g_hooked = true;
        success = true;
        Wh_Log(L"Hooks installed");
    } catch (...) {
        Wh_Log(L"Hook failed: %08X", winrt::to_hresult().value);
    }

    if (SUCCEEDED(hr)) CoUninitialize();
    return success;
}

void CALLBACK RetryTimerProc(HWND, UINT, UINT_PTR, DWORD) {
    if (g_unloading || g_hooked || g_retryCount >= MAX_RETRIES) {
        if (g_retryTimer) {
            KillTimer(nullptr, g_retryTimer);
            g_retryTimer = 0;
        }
        return;
    }
    g_retryCount++;
    if (TryHookControlCenter(true)) {
        if (g_retryTimer) {
            KillTimer(nullptr, g_retryTimer);
            g_retryTimer = 0;
        }
    }
}

void StartRetryTimer() {
    if (g_retryTimer || g_hooked || g_unloading) return;
    g_retryCount = 0;
    g_retryTimer = SetTimer(nullptr, 0, RETRY_INTERVAL_MS, RetryTimerProc);
}

HMODULE WINAPI LoadLibraryExW_Hook(LPCWSTR name, HANDLE file, DWORD flags) {
    HMODULE module = LoadLibraryExW_Original(name, file, flags);
    if (module && !g_hooked && GetModuleHandleW(L"ControlCenter.dll") == module) {
        if (!TryHookControlCenter(true))
            StartRetryTimer();
    }
    return module;
}

}  // namespace

BOOL Wh_ModInit() {
    g_hideMedia  = Wh_GetIntSetting(L"hideMedia") != 0;
    g_hideVolume = Wh_GetIntSetting(L"hideVolume") != 0;

    if (!g_hideMedia && !g_hideVolume)
        return FALSE;

    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    if (!kernelbase) return FALSE;

    auto target = GetProcAddress(kernelbase, "LoadLibraryExW");
    if (!target ||
        !Wh_SetFunctionHook(reinterpret_cast<void*>(target),
                            reinterpret_cast<void*>(LoadLibraryExW_Hook),
                            reinterpret_cast<void**>(&LoadLibraryExW_Original))) {
        return FALSE;
    }

    if (!TryHookControlCenter(false))
        StartRetryTimer();

    return TRUE;
}

void Wh_ModAfterInit() {
    if (!TryHookControlCenter(true))
        StartRetryTimer();
}

BOOL Wh_ModSettingsChanged(BOOL* reload) {
    bool newMedia  = Wh_GetIntSetting(L"hideMedia") != 0;
    bool newVolume = Wh_GetIntSetting(L"hideVolume") != 0;

    if (newMedia != g_hideMedia || newVolume != g_hideVolume) {
        *reload = TRUE;
    }
    return TRUE;
}

void Wh_ModBeforeUninit() {
    g_unloading = true;
    if (g_retryTimer) {
        KillTimer(nullptr, g_retryTimer);
        g_retryTimer = 0;
    }

    std::vector<std::shared_ptr<State>> cleanup;
    {
        std::lock_guard lock(g_mutex);
        if (g_states) cleanup.swap(*g_states);
        g_states.reset();
    }

    for (auto const& state : cleanup) {
        try {
            if (state->dispatcher) {
                auto asyncOp = state->dispatcher.RunAsync(
                    winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                    [state]() {
                        if (auto media = state->media.get())
                            RevokeLoaded(state, media);
                        for (auto it = state->saved.rbegin(); it != state->saved.rend(); ++it)
                            it->Restore();
                        state->saved.clear();
                        state->media = {};
                        state->dispatcher = nullptr;
                    });
                asyncOp.get();
            }
        } catch (...) {}
    }
}
