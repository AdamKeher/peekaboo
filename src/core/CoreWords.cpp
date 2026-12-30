#include "CoreWords.h"

#include <regex>
#include <utility>
#include <vector>

namespace adm::core {

namespace {

struct Rule
{
    std::regex pattern;
    const char* replacement;
};

const std::vector<Rule>& Rules()
{
    static const std::vector<Rule> rules = [] {
        std::vector<Rule> r;
        const auto add = [&](const char* pattern, const char* replacement) {
            r.push_back(
                {std::regex(pattern, std::regex::ECMAScript | std::regex::optimize), replacement});
        };
        // "(needs core 1.135.0)", "(PuAE 1.131.2 or later)", "(needs PuAE >= 1.78.0)",
        // "(core older than PuAE 1.36.0?)": a parenthesis that names a version goes.
        add(R"(\s*\([^()]*\b(?:core|PuAE)\s*(?:>=\s*)?\d+\.\d+[^()]*\))", "");
        // "X needs core 1.112.0 or later" -> "X isn't in this core".
        add(R"(\bneeds core \d+(?:\.\d+)+(?: or later)?)", "isn't in this core");
        add(R"(\bneed core \d+(?:\.\d+)+(?: or later)?)", "aren't in this core");
        add(R"(\bNeeds core \d+(?:\.\d+)+(?: or later)?)", "Not in this core");
        // "is a machine running on core 1.114.0 or later?"
        add(R"( on core \d+(?:\.\d+)+ or later\?)", "?");
        add(R"(\bPuAE core\b)", "core");
        add(R"(\bPuAE (accepted|rejected)\b)", "the core $1");
        add(R"(\breinitialise PuAE\b)", "reinitialise the core");
        // "... patch - rebuild it." / "...; rebuild the core, ..." / "(rebuild PuAE)".
        add(R"(\s*[-;]\s*rebuild (?:it|the core)\b[^.)]*)", "");
        add(R"(\s*\([Rr]ebuild\b[^)]*\))", "");
        add(R"(\bpredates (?:the |adm_\w+ )?)", "has no ");
        add(R"(\s+\.)", ".");
        return r;
    }();
    return rules;
}

} // namespace

bool CoreWordsApply(const std::string& text)
{
    for (const char* marker : {"core 1.", "PuAE", "ebuild", "predates"})
        if (text.find(marker) != std::string::npos)
            return true;
    return false;
}

std::string CoreWords(const std::string& text)
{
    if (!CoreWordsApply(text))
        return text;
    std::string out = text;
    for (const Rule& rule : Rules())
        out = std::regex_replace(out, rule.pattern, rule.replacement);
    return out;
}

} // namespace adm::core
