#pragma once

#include <string_view>

namespace larp::presets {

struct Setting {
  std::string_view name;
  std::string_view value;
  std::string_view why;
};

inline constexpr Setting kLowSettings[] = {
    {"resolution", "1920x1080", "targets sized by the output take less of the card's memory"},
    {"frame_rate", "30", "an even 30 rather than an uneven 40"},
};

inline constexpr Setting kLowestSettings[] = {
    {"resolution", "1280x720", "targets sized by the output take less of the card's memory"},
    {"frame_rate", "30", "an even 30 rather than an uneven 40"},
    {"texture_detail", "1 level down", "streamed textures take about a quarter of the memory"},
    {"rt_dynamic_shadows", "off", "fewer ray-traced shadows"},
    {"bvh_quality", "low", "smaller ray-tracing structures"},
};

}
