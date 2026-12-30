#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

namespace adm::ui {

/// A window a workspace has open.
struct PictureWindow
{
    std::string label;   // as the menus name it
    std::string iniName; // its [Window] section in the saved layout
    std::string icon;    // FontAwesome glyph, or empty
    bool screen = false; // the emulator: drawn as a screen
};

/**
 * @brief A workspace's windows as boxes, for a picture of it that is not a screenshot.
 *
 * Made from the layout the workspace saves, so it shows what loading the workspace gives,
 * a workspace the user saved included. Corners are fractions of the main window.
 */
struct WorkspacePicture
{
    struct Frame
    {
        ImVec2 min, max;
        std::vector<PictureWindow> tabs; // the windows docked together here, in tab order
        size_t selected = 0;             // the tab on top
        int parent = -1;                 // the frame of the panel this one is inside of
    };
    std::vector<Frame> frames;   // back to front, a panel's before those inside it
    float aspect = 16.0f / 9.0f; // width / height of the main window
    float menuBottom = 0.0f;     // where the menu and tool bars end
};

/// @p ini is the workspace's saved ImGui layout, @p open the windows it has open. A window behind
/// another tab has no frame, nor has anything docked in a panel that is behind one. Empty when the
/// layout has no dock space.
WorkspacePicture BuildWorkspacePicture(std::string_view ini,
                                       const std::vector<PictureWindow>& open);

/// Draws @p picture as the next item, as large as fits in @p size at its own shape. Hovering a
/// frame lists the windows in it.
void DrawWorkspacePicture(const WorkspacePicture& picture, ImVec2 size);

} // namespace adm::ui
