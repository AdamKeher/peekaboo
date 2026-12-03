#pragma once

#include "../../core/UpdateChecker.h"

namespace adm::ui {

/// Help > Check for Updates: asks GitHub for the latest release and offers its page.
class UpdateView
{
public:
    /// Open the dialog and start a fresh check.
    void Open();
    void Draw();

private:
    core::UpdateChecker m_checker;
    bool m_isOpen = false;
    bool m_openRequested = false;
};

} // namespace adm::ui
