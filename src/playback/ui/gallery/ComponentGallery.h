#pragma once

#include <array>
#include <string>

namespace playback::ui::gallery {

struct GalleryState {
    std::string         searchQuery{"Overworld"};
    std::string         emptySearchQuery{};
    int                 selectedSegment{1};
    bool                switchOn{true};
    bool                switchOff{false};
    bool                checkboxChecked{true};
    bool                checkboxUnchecked{false};
    std::array<bool, 4> filterChips{{true, false, true, false}};
    float               sliderValue{0.65f};
    int                 selectedListRow{1};
    bool                collapsibleCardOpen{true};
    int                 capsuleActionIndex{0};
    bool                capsuleExpanded{true};
};

void drawComponentGallery(GalleryState& state);

} // namespace playback::ui::gallery
