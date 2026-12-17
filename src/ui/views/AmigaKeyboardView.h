#pragma once

#include <functional>
#include <set>

namespace adm {
class AmigaEmulator;
}

namespace adm::ui {

/**
 * @brief The Amiga Keyboard window: an A500 keyboard to click.
 *
 * A key is down while the mouse holds it. Shift, Ctrl, Alt and the Amiga keys latch instead: a
 * click holds one down until the next ordinary key is released (or the modifier is clicked
 * again), so a combination such as Ctrl+Left Amiga+Right Amiga can be typed with one hand.
 * Keys held by any means - the host keyboard, a controller binding, an injected press - light
 * up. Everything stays visible and is disabled while no machine is running.
 */
class AmigaKeyboardView
{
public:
    void Draw();

    bool* GetOpenStatePtr() { return &m_isOpen; }
    bool IsOpen() const { return m_isOpen; }

    // The emulator to type into; may return null.
    std::function<AmigaEmulator*()> getEmulator;

private:
    void Press(AmigaEmulator* emu, int code);
    void Release(AmigaEmulator* emu, int code);
    void ReleaseAll(AmigaEmulator* emu);

    bool m_isOpen = false;
    int m_momentary = -1;     // the ordinary key the mouse is holding down
    std::set<int> m_latched;  // modifiers clicked down
    bool m_wasUsable = false; // a machine was running last frame
};

} // namespace adm::ui
