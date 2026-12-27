#include "ps2/buttons.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace ps2 {

namespace {

std::atomic<PadLabels> g_labels{PadLabels::None};

enum class Choice { Auto, Xbox, PlayStation };

Choice choice() {
    static const Choice c = [] {
        const char *e = std::getenv("PS2_BUTTONS");
        const std::string v = e ? e : "";
        if (v == "xbox") return Choice::Xbox;
        if (v == "ps") return Choice::PlayStation;
        if (!v.empty() && v != "auto") std::fprintf(stderr, "[buttons] PS2_BUTTONS=%s is not auto, xbox or ps: auto\n", v.c_str());
        return Choice::Auto;
    }();
    return c;
}

}

void set_pad_labels(PadLabels labels) {
    const PadLabels old = g_labels.exchange(labels);
    if ((old == PadLabels::Xbox) != (labels == PadLabels::Xbox) && choice() == Choice::Auto)
        std::fprintf(stderr, "[buttons] prompts show %s\n", labels == PadLabels::Xbox ? "Xbox buttons" : "PlayStation buttons");
}

bool xbox_prompts() {
    const Choice c = choice();
    return c == Choice::Xbox || (c == Choice::Auto && g_labels.load(std::memory_order_relaxed) == PadLabels::Xbox);
}

}
