#pragma once

#include <imgui.h>
#include <functional>
#include <memory>

#include "../../core/BitplaneLayout.h"
#include "AddressActions.h"

namespace adm::core {
struct BlitRecord;
class UserPreferences;
} // namespace adm::core

namespace adm::ui {

class EmulatorView;
class BitplanesView;
class BitplaneDisplayView;

// The Bitplanes window: a Display tab (the planes the emulator window's picture was drawn from,
// BitplaneDisplayView) and a Decoder tab (memory decoded from the bitplane registers,
// BitplanesView).
class DebuggerBitplanesView
{
public:
    explicit DebuggerBitplanesView(EmulatorView* emulatorView);
    ~DebuggerBitplanesView();

    void Draw();
    void Clear();
    bool* GetOpenPtr() { return &m_open; }
    void Restore(bool open);
    void SetTurboSuppressed(bool v) { m_turboSuppressed = v; }

    void SetOnJumpToMemory(std::function<void(uint32_t)> cb);
    void SetAddressContext(const AddressActionContext* ctx);
    void SetUserPreferences(core::UserPreferences* preferences);

    core::BitplaneLayout GetBitplaneLayout();

    // Forward the frame's active blit (nullptr = none) to the underlying view for highlighting.
    void SetActiveBlit(const core::BlitRecord* rec);

private:
    static constexpr int kTabDisplay = 0;
    static constexpr int kTabDecoder = 1;

    EmulatorView* m_emulatorView;
    core::UserPreferences* m_userPreferences = nullptr;
    bool m_open = false;
    bool m_noFocus = false;
    bool m_turboSuppressed = false;
    int m_tab = kTabDisplay;
    bool m_selectTab = true; // select m_tab on the next draw (the stored one, at start)

    std::unique_ptr<BitplaneDisplayView> m_displayView;
    std::unique_ptr<BitplanesView> m_bitplanesView;
};

} // namespace adm::ui
