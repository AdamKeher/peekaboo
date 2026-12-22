#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace adm::ui {

/**
 * @brief A saved layout made safe to load while windows are open: the dock ids ImGui can't
 * re-dock a live window into are taken out.
 *
 * ImGui keeps a window's DockId after the floating dock node it sat in is deleted (closing a
 * node's last window deletes the node), so that Begin() can rebuild the node when the window
 * opens again - and it saves the window that way. Loading such a layout at boot is fine: no
 * window exists yet. Loading it at run time is not: LoadIniSettingsFromMemory re-docks every
 * window drawn last frame straight into the node its [Window] section names, and only asserts
 * that the node exists. In a release build it dereferences null (DockNodeAddWindow), which is
 * how opening a session or workspace crashed the app. The built-in default layout carried two
 * such windows ("Identify Disk" and "DMS Information", in node 0xA), so every workspace and
 * session saved from it does too.
 *
 * Returns @p layout with the DockId line removed from each [Window] section whose dock id names
 * no DockSpace or DockNode in the layout's [Docking] data, for the windows @p isLive says ImGui
 * would re-dock now. Such a window opens undocked, where it was. The others keep their dock id,
 * which Begin() handles as ImGui means it to. Every other byte is kept. The names of the windows
 * changed are appended to @p undocked when it is given.
 */
std::string DropOrphanDockIds(std::string_view layout,
                              const std::function<bool(std::string_view windowName)>& isLive,
                              std::vector<std::string>* undocked = nullptr);

/**
 * @brief Whether loading a layout now would re-dock the window a [Window] section names: it
 * exists and was drawn last frame (DockContextBuildAddWindowsToNodes's own test).
 *
 * Needs a current ImGui context. @p windowName is the section's name, which ImGui hashes as it
 * does a window's title ("Title###Id" and "Id" are the same window).
 */
bool WindowWouldRedockOnLoad(std::string_view windowName);

/// DropOrphanDockIds with WindowWouldRedockOnLoad: the layout as it can be loaded this frame.
std::string LayoutSafeToLoadNow(std::string_view layout,
                                std::vector<std::string>* undocked = nullptr);

} // namespace adm::ui
