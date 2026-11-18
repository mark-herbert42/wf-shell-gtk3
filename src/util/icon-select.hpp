#include <map>
#include <vector>
#include <string>
#include <limits>

std::string icon_from_range(std::map<double, std::vector<std::string>> icons, double value);

// the number in the first term is the maximal value at which this icon will be shown
// selection values of the tables are expected to be ordered from least to greatest
// the vector of icons is the different possibilites of icons to show,
// with the prefered one as the first. This is to be able to use non-standard icons
// if they are present in the current theme, and fall back to a standard one if not.

const std::map<double, std::vector<std::string>> volume_icons = {
    {std::numeric_limits<double>::min(), {"emblem-unreadable"}},
    {0.0, {"audio-volume-muted"}},
    {0.33, {"audio-volume-low"}},
    {0.66, {"audio-volume-medium"}},
    {1.0, {"audio-volume-high"}},
    {std::numeric_limits<double>::max(), {"audio-volume-high-danger", "dialog-warning"}}
};

const std::map<double, std::vector<std::string>> brightness_display_icons = {
    // value <= -0.5 (e.g. -1 used for "no controllable display") -> unavailable
    {-0.5, {"emblem-unreadable"}},
    // 0.0 .. 1.0 -> a real brightness icon. Most icon themes only ship the
    // generic "display-brightness-symbolic"; the level-specific names are kept
    // as preferred entries for themes that do provide them.
    {1.0, {"display-brightness-symbolic"}},
    // value > 1.0 -> out of range, unavailable
    {std::numeric_limits<double>::max(), {"emblem-unreadable"}},
};
