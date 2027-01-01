#pragma once

#include <hb.h>

#include <limits>
#include <vector>

// Upstream HarfBuzz stores opaque IDs rather than LTAT/RTAT in the buffer.
// Keep immutable instance records scoped to one API call, shared by its fonts.
class FontInstances {
 public:
  void attach(hb_font_t* font) {
    hb_font_set_instance_func(font, access, this);
  }

  static hb_glyph_tatweels_t tatweels(hb_font_t* font, const hb_glyph_info_t& info) {
    hb_glyph_tatweels_t result{};
    if (info.instance_id) {
      auto copy = info;
      hb_font_access_instance(font, HB_INSTANCE_READ_TATWEELS, &copy, &result);
    }
    return result;
  }

 private:
  struct Instance {
    hb_glyph_tatweels_t tatweels{};
    hb_glyph_provenance_t positioning{};
  };
  std::vector<Instance> entries_;

  static hb_bool_t access(hb_font_t*, hb_glyph_instance_operation_t operation,
                          hb_glyph_info_t* info, void* payload, void* context) {
    auto& entries = static_cast<FontInstances*>(context)->entries_;
    Instance entry = info->instance_id ? entries[info->instance_id - 1] : Instance{};
    switch (operation) {
      case HB_INSTANCE_READ_TATWEELS:
        *static_cast<hb_glyph_tatweels_t*>(payload) = entry.tatweels;
        return true;
      case HB_INSTANCE_WRITE_TATWEELS:
        entry.tatweels = *static_cast<const hb_glyph_tatweels_t*>(payload);
        break;
      case HB_INSTANCE_READ_POSITIONING:
        *static_cast<hb_glyph_provenance_t*>(payload) = entry.positioning;
        return true;
      case HB_INSTANCE_WRITE_POSITIONING:
        entry.positioning = *static_cast<const hb_glyph_provenance_t*>(payload);
        break;
      case HB_INSTANCE_CLEAR_POSITIONING:
        entry.positioning = {};
        break;
      case HB_INSTANCE_ADJUST_PARAMETERS: {
        const auto& changes = *static_cast<const hb_glyph_parameter_adjustments_t*>(payload);
        for (unsigned i = 0; i < changes.count; ++i) {
          const auto& change = changes.adjustments[i];
          if (change.parameter > 1) return false;
          auto& value = change.parameter == 0 ? entry.tatweels.left : entry.tatweels.right;
          if (change.operation == HB_GLYPH_PARAMETER_SET) value = change.value;
          else value += change.value;
        }
        break;
      }
    }
    if (entries.size() >= std::numeric_limits<decltype(info->instance_id)>::max()) return false;
    try {
      entries.push_back(entry);
    } catch (...) {
      // Never throw through HarfBuzz's C callback.
      return false;
    }
    info->instance_id = static_cast<decltype(info->instance_id)>(entries.size());
    return true;
  }
};
