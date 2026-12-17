#include "FileDrop.h"

namespace adm::ui::file_drop {

namespace {
std::vector<std::string> s_posted;
std::vector<std::string> s_frame;
} // namespace

void Post(const std::vector<std::string>& paths)
{
    s_posted.insert(s_posted.end(), paths.begin(), paths.end());
}

void BeginFrame()
{
    s_frame = std::move(s_posted);
    s_posted.clear();
}

bool Pending() { return !s_frame.empty(); }

const std::vector<std::string>& Paths() { return s_frame; }

std::vector<std::string> Take()
{
    std::vector<std::string> out = std::move(s_frame);
    s_frame.clear();
    return out;
}

} // namespace adm::ui::file_drop
