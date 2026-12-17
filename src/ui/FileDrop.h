#pragma once

#include <string>
#include <vector>

// Files dropped on the main window from the host's file manager.
//
// GLFW reports a drop with the cursor already moved to where it landed (on Windows it handles
// WM_DROPFILES by posting the drop point first), so the frame after the drop is drawn with ImGui's
// mouse over the drop point. A widget that accepts files asks, while it is hovered, whether a drop
// is pending and takes it; whatever nobody took is opened as documents at the end of the frame.
// That keeps hit-testing where it belongs: an item hidden behind another window is not hovered,
// so it cannot take a drop meant for the window in front.
namespace adm::ui::file_drop {

// From GLFW's drop callback (main thread, during event polling) or a synthetic ui_drop_files.
void Post(const std::vector<std::string>& paths);
// Once a frame, before anything is drawn: the drop posted since the last frame becomes this
// frame's. One left untaken by the previous frame has been handled and is gone.
void BeginFrame();
// A drop this frame that nobody has taken yet.
[[nodiscard]] bool Pending();
[[nodiscard]] const std::vector<std::string>& Paths();
// Take the pending drop; Pending() is false after this.
std::vector<std::string> Take();

} // namespace adm::ui::file_drop
