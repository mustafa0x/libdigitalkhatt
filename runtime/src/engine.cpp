#include "digitalkhatt/engine.h"
#include "FontInstances.h"

#include "digitalkhatt/justify/FeatureJustifier.h"

#include <hb.h>
#include <hb-ot.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

template <typename T, void (*Destroy)(T*)>
struct HbDeleter {
  void operator()(T* value) const {
    if (value) Destroy(value);
  }
};

template <typename T, void (*Destroy)(T*)>
using HbPtr = std::unique_ptr<T, HbDeleter<T, Destroy>>;

using Blob = HbPtr<hb_blob_t, hb_blob_destroy>;
using Face = HbPtr<hb_face_t, hb_face_destroy>;
using Font = HbPtr<hb_font_t, hb_font_destroy>;
using Buffer = HbPtr<hb_buffer_t, hb_buffer_destroy>;

constexpr hb_tag_t kRequiredTables[] = {
    HB_TAG('C', 'F', 'F', '2'),
    HB_TAG('G', 'S', 'U', 'B'),
    HB_TAG('G', 'P', 'O', 'S'),
    HB_TAG('G', 'D', 'E', 'F'),
};
constexpr hb_tag_t kRuntimeTables[] = {
    HB_TAG('J', 'T', 'S', 'T'),
    HB_TAG('f', 'v', 'a', 'r'),
    HB_TAG('H', 'V', 'A', 'R'),
};
constexpr hb_tag_t kLeftTatweelAxis = HB_TAG('L', 'T', 'A', 'T');
constexpr hb_tag_t kRightTatweelAxis = HB_TAG('R', 'T', 'A', 'T');

bool valid_tatweel_axis(const hb_ot_var_axis_info_t& axis) {
  return std::isfinite(axis.min_value) && std::isfinite(axis.default_value) &&
         std::isfinite(axis.max_value) && axis.min_value < 0.0f &&
         axis.default_value == 0.0f && axis.max_value > 0.0f;
}

bool has_runtime_axes(hb_face_t* face) {
  if (hb_ot_var_get_axis_count(face) != 2) return false;

  hb_ot_var_axis_info_t left{};
  hb_ot_var_axis_info_t right{};
  return hb_ot_var_find_axis_info(face, kLeftTatweelAxis, &left) &&
         hb_ot_var_find_axis_info(face, kRightTatweelAxis, &right) &&
         left.axis_index == 0 && right.axis_index == 1 &&
         valid_tatweel_axis(left) && valid_tatweel_axis(right);
}

bool has_table(hb_face_t* face, hb_tag_t tag) {
  Blob table{hb_face_reference_table(face, tag)};
  return table && hb_blob_get_length(table.get()) != 0;
}

double effective_font_scale(uint32_t upem, double requested_scale) {
  if (!std::isfinite(requested_scale) || requested_scale <= 0) return 0;
  const double scaled_upem = upem * requested_scale;
  if (scaled_upem < 1 || scaled_upem > std::numeric_limits<int>::max()) {
    return 0;
  }
  return static_cast<int>(std::lround(scaled_upem)) /
         static_cast<double>(upem);
}

Font create_font(hb_face_t* face, uint32_t upem, double scale = 1.0) {
  const double effective_scale = effective_font_scale(upem, scale);
  if (effective_scale == 0) return {};
  Font font{hb_font_create(face)};
  if (!font) return {};
  hb_ot_font_set_funcs(font.get());
  const auto font_scale = static_cast<int>(
      std::lround(upem * effective_scale));
  hb_font_set_scale(font.get(), font_scale, font_scale);
  hb_font_set_ppem(font.get(), upem, upem);
  return font;
}

struct DrawContext {
  const dk_path_sink_v1_t* sink;
  dk_status_t status = DK_STATUS_OK;
};

template <typename Callback, typename... Args>
void emit_path_command(DrawContext& context, Callback callback,
                       Args... arguments) {
  if (context.status == DK_STATUS_OK) {
    context.status = callback(context.sink->user_data, arguments...);
  }
}

void move_to(hb_draw_funcs_t*, void* data, hb_draw_state_t*, float x, float y,
             void*) {
  auto& context = *static_cast<DrawContext*>(data);
  emit_path_command(context, context.sink->move_to, x, y);
}

void line_to(hb_draw_funcs_t*, void* data, hb_draw_state_t*, float x, float y,
             void*) {
  auto& context = *static_cast<DrawContext*>(data);
  emit_path_command(context, context.sink->line_to, x, y);
}

void quadratic_to(hb_draw_funcs_t*, void* data, hb_draw_state_t*, float cx,
                  float cy, float x, float y, void*) {
  auto& context = *static_cast<DrawContext*>(data);
  emit_path_command(context, context.sink->quadratic_to, cx, cy, x, y);
}

void cubic_to(hb_draw_funcs_t*, void* data, hb_draw_state_t*, float c1x,
              float c1y, float c2x, float c2y, float x, float y, void*) {
  auto& context = *static_cast<DrawContext*>(data);
  emit_path_command(context, context.sink->cubic_to, c1x, c1y, c2x, c2y, x,
                    y);
}

void close_path(hb_draw_funcs_t*, void* data, hb_draw_state_t*, void*) {
  auto& context = *static_cast<DrawContext*>(data);
  emit_path_command(context, context.sink->close_path);
}

hb_draw_funcs_t* draw_functions() {
  static hb_draw_funcs_t* functions = [] {
    hb_draw_funcs_t* value = hb_draw_funcs_create();
    hb_draw_funcs_set_move_to_func(value, move_to, nullptr, nullptr);
    hb_draw_funcs_set_line_to_func(value, line_to, nullptr, nullptr);
    hb_draw_funcs_set_quadratic_to_func(value, quadratic_to, nullptr, nullptr);
    hb_draw_funcs_set_cubic_to_func(value, cubic_to, nullptr, nullptr);
    hb_draw_funcs_set_close_path_func(value, close_path, nullptr, nullptr);
    hb_draw_funcs_make_immutable(value);
    return value;
  }();
  return functions;
}

bool valid_sink(const dk_path_sink_v1_t* sink) {
  return sink && sink->struct_size >= DK_PATH_SINK_V1_SIZE &&
         sink->move_to && sink->line_to && sink->quadratic_to &&
         sink->cubic_to && sink->close_path;
}

}  // namespace

struct dk_engine {
  Face face;
  uint32_t upem;
  uint32_t glyph_count;
  dk_page_profile_t profile;

  dk_engine(Face font_face, uint32_t units_per_em,
            uint32_t font_glyph_count, dk_page_profile_t page_profile)
      : face(std::move(font_face)),
        upem(units_per_em),
        glyph_count(font_glyph_count),
        profile(page_profile) {}
};

struct GlyphResult {
  uint32_t glyph_id = 0;
  uint32_t cluster = 0;
  int32_t x_advance = 0;
  int32_t y_advance = 0;
  int32_t x_offset = 0;
  int32_t y_offset = 0;
  double left_tatweel = 0;
  double right_tatweel = 0;
};

struct dk_line {
  std::vector<GlyphResult> glyphs;
  int64_t width = 0;
};

struct dk_page_glyph_result {
  uint32_t glyph_id = 0;
  uint32_t cluster = 0;
  double x_advance = 0;
  double y_advance = 0;
  double x_offset = 0;
  double y_offset = 0;
  double left_tatweel = 0;
  double right_tatweel = 0;
};

struct dk_page_line_result {
  std::vector<dk_page_glyph_result> glyphs;
  uint32_t flags = 0;
  dk_page_line_role_t role = DK_PAGE_LINE_ROLE_ORDINARY;
  dk_page_alignment_t alignment = DK_PAGE_ALIGNMENT_DISTRIBUTE;
  double x_origin = 0;
  double desired_width = 0;
  double final_width = 0;
  double font_scale = 1;
  double x_scale = 1;
};

struct dk_page {
  std::vector<dk_page_line_result> lines;
};

namespace {

template <typename T>
bool prepare_output(T* output, uint32_t required_size) {
  if (!output) return false;
  const uint32_t supplied_size = output->struct_size;
  const size_t clear_size =
      supplied_size < required_size ? supplied_size : required_size;
  if (clear_size != 0) std::memset(output, 0, clear_size);
  if (supplied_size >= sizeof(output->struct_size)) {
    output->struct_size = supplied_size;
  }
  return supplied_size >= required_size;
}

namespace dk = digitalkhatt;

class RuntimeFeatureProvider final
    : public dk::justify::FeatureJustificationLayout {
 public:
  explicit RuntimeFeatureProvider(const dk_engine_t& engine)
      : engine_(engine) {}

  hb_font_t* createFont(double scale, bool) override {
    auto font = create_font(engine_.face.get(), engine_.upem, scale);
    instances_.attach(font.get());
    return font.release();
  }
  std::string glyphName(hb_font_t* font, hb_codepoint_t glyph) const override {
    char name[128];
    return hb_font_get_glyph_name(font, glyph, name, sizeof(name)) ? name : "";
  }
  bool useLegacyWidthMeasurement() const override {
    return engine_.profile == DK_PAGE_PROFILE_MADINAH_1441_V1;
  }
  std::span<const hb_feature_t> measurementFeatures() const override {
    if (useLegacyWidthMeasurement()) return {};
    return FeatureJustificationLayout::measurementFeatures();
  }
  double effectiveFontScale(double scale) const override {
    if (engine_.profile != DK_PAGE_PROFILE_MADINAH_1441_V1) return scale;
    return std::max(1.0, std::round(engine_.upem * scale)) / engine_.upem;
  }
  bool useMadinahSpaceBudgets() const override { return true; }
  int scaleBy() const override { return 0; }
  int topSpace() const override { return 0; }
  int interLineSpacing() const override { return 0; }

 private:
  const dk_engine_t& engine_;
  FontInstances instances_;
};

bool valid_utf16(const uint16_t* text, size_t length) {
  for (size_t index = 0; index < length; ++index) {
    const uint16_t unit = text[index];
    if (unit >= 0xd800u && unit <= 0xdbffu) {
      if (++index >= length || text[index] < 0xdc00u ||
          text[index] > 0xdfffu) {
        return false;
      }
    } else if (unit >= 0xdc00u && unit <= 0xdfffu) {
      return false;
    }
  }
  return true;
}

bool valid_page_options(const dk_engine_t& engine,
                        const dk_page_options_v1_t* options,
                        size_t line_count) {
  if (!options || options->struct_size < DK_PAGE_OPTIONS_V1_SIZE ||
      options->profile != engine.profile ||
      options->flags != 0 || options->page_width <= 0 ||
      options->line_stride < DK_PAGE_LINE_INPUT_V1_SIZE || line_count == 0 ||
      line_count > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      line_count > std::numeric_limits<size_t>::max() / options->line_stride) {
    return false;
  }
  return engine.upem <=
         static_cast<uint32_t>(std::numeric_limits<int>::max());
}

void read_page_line(const dk_page_line_input_v1_t* lines, size_t stride,
                    size_t index, dk_page_line_input_v1_t* output) {
  std::memset(output, 0, sizeof(*output));
  const auto* bytes = reinterpret_cast<const unsigned char*>(lines);
  std::memcpy(output, bytes + index * stride, DK_PAGE_LINE_INPUT_V1_SIZE);
}

bool valid_page_line(const dk_page_line_input_v1_t& line, size_t stride,
                     int32_t page_width) {
  if (line.struct_size < DK_PAGE_LINE_INPUT_V1_SIZE ||
      line.struct_size > stride ||
      (line.flags & ~DK_PAGE_LINE_FLAG_ALTERNATE_BASMALA) != 0 ||
      !line.text || line.text_length == 0 ||
      line.text_length >
          static_cast<uint64_t>(std::numeric_limits<int>::max()) ||
      line.desired_width < 0 || line.desired_width > page_width ||
      line.role > DK_PAGE_LINE_ROLE_BASMALA ||
      line.alignment > DK_PAGE_ALIGNMENT_DISTRIBUTE ||
      !valid_utf16(line.text, static_cast<size_t>(line.text_length))) {
    return false;
  }
  if (line.role == DK_PAGE_LINE_ROLE_ORDINARY && line.desired_width == 0) {
    return false;
  }
  if ((line.flags & DK_PAGE_LINE_FLAG_ALTERNATE_BASMALA) != 0 &&
      line.role != DK_PAGE_LINE_ROLE_BASMALA) {
    return false;
  }
  return true;
}

dk::LineType to_line_type(dk_page_line_role_t role) {
  switch (role) {
    case DK_PAGE_LINE_ROLE_ORDINARY: return dk::LineType::Line;
    case DK_PAGE_LINE_ROLE_SURAH_HEADING: return dk::LineType::Sura;
    case DK_PAGE_LINE_ROLE_BASMALA: return dk::LineType::Bism;
  }
  return dk::LineType::Line;
}

dk::LineJustification to_alignment(dk_page_alignment_t alignment) {
  return alignment == DK_PAGE_ALIGNMENT_CENTER
             ? dk::LineJustification::Center
             : dk::LineJustification::Distribute;
}

bool valid_page_glyph(const dk_engine_t& engine,
                      const dk::GlyphLayoutInfo& glyph,
                      uint64_t text_length) {
  return glyph.codepoint >= 0 &&
         static_cast<uint32_t>(glyph.codepoint) < engine.glyph_count &&
         glyph.cluster >= 0 &&
         static_cast<uint64_t>(glyph.cluster) < text_length &&
         std::isfinite(glyph.parameters.lefttatweel) &&
         std::isfinite(glyph.parameters.righttatweel) &&
         std::abs(glyph.parameters.lefttatweel) <= 1.0 &&
         std::abs(glyph.parameters.righttatweel) <= 1.0;
}

dk_status_t finish_engine(Blob blob, dk_page_profile_t profile,
                          dk_engine_t** out_engine) {
  if (!blob || hb_blob_get_length(blob.get()) == 0) {
    return DK_STATUS_INVALID_FONT;
  }

  Face face{hb_face_create(blob.get(), 0)};
  const uint32_t glyph_count = face ? hb_face_get_glyph_count(face.get()) : 0;
  if (!face || glyph_count == 0) return DK_STATUS_INVALID_FONT;

  const uint32_t upem = hb_face_get_upem(face.get());
  if (upem == 0 ||
      upem > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    return DK_STATUS_INVALID_FONT;
  }
  for (const hb_tag_t tag : kRequiredTables) {
    if (!has_table(face.get(), tag)) return DK_STATUS_UNSUPPORTED_FONT;
  }
  const bool runtime = profile == DK_PAGE_PROFILE_MADINAH_1441_V1;
  for (const hb_tag_t tag : kRuntimeTables) {
    if (has_table(face.get(), tag) != runtime) return DK_STATUS_UNSUPPORTED_FONT;
  }
  if (runtime ? !has_runtime_axes(face.get())
              : upem != 1000 || hb_ot_var_get_axis_count(face.get()) != 0) {
    return DK_STATUS_UNSUPPORTED_FONT;
  }
  hb_face_make_immutable(face.get());

  auto engine =
      std::make_unique<dk_engine>(std::move(face), upem, glyph_count, profile);
  *out_engine = engine.release();
  return DK_STATUS_OK;
}

}  // namespace

extern "C" {

uint32_t dk_engine_abi_version(void) { return DK_ENGINE_ABI_VERSION; }

const char* dk_status_message(dk_status_t status) {
  switch (status) {
    case DK_STATUS_OK: return "ok";
    case DK_STATUS_INVALID_ARGUMENT: return "invalid argument";
    case DK_STATUS_OUT_OF_MEMORY: return "out of memory";
    case DK_STATUS_IO_ERROR: return "I/O error";
    case DK_STATUS_INVALID_FONT: return "invalid font";
    case DK_STATUS_UNSUPPORTED_FONT: return "unsupported DigitalKhatt font";
    case DK_STATUS_SHAPING_FAILED: return "shaping failed";
    case DK_STATUS_INTERNAL_ERROR: return "internal error";
    case DK_STATUS_CANCELLED: return "cancelled";
  }
  return "unknown status";
}

dk_status_t dk_engine_create_from_file(const char* font_path,
                                        dk_engine_t** out_engine) {
  return dk_engine_create_from_file_for_profile_v1(
      font_path, DK_PAGE_PROFILE_MADINAH_1441_V1, out_engine);
}

dk_status_t dk_engine_create_from_file_for_profile_v1(
    const char* font_path, dk_page_profile_t profile, dk_engine_t** out_engine) {
  if (!out_engine) return DK_STATUS_INVALID_ARGUMENT;
  *out_engine = nullptr;
  if (!font_path || !*font_path ||
      (profile != DK_PAGE_PROFILE_MADINAH_1441_V1 &&
       profile != DK_PAGE_PROFILE_MADINAH_1405_V1)) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  try {
    Blob blob{hb_blob_create_from_file_or_fail(font_path)};
    if (!blob) return DK_STATUS_IO_ERROR;
    return finish_engine(std::move(blob), profile, out_engine);
  } catch (const std::bad_alloc&) {
    return DK_STATUS_OUT_OF_MEMORY;
  } catch (...) {
    return DK_STATUS_INTERNAL_ERROR;
  }
}

dk_status_t dk_engine_create_from_memory(const void* font_data, size_t font_size,
                                          dk_engine_t** out_engine) {
  return dk_engine_create_from_memory_for_profile_v1(
      font_data, font_size, DK_PAGE_PROFILE_MADINAH_1441_V1, out_engine);
}

dk_status_t dk_engine_create_from_memory_for_profile_v1(
    const void* font_data, size_t font_size, dk_page_profile_t profile,
    dk_engine_t** out_engine) {
  if (!out_engine) return DK_STATUS_INVALID_ARGUMENT;
  *out_engine = nullptr;
  if (!font_data || font_size == 0 ||
      font_size > std::numeric_limits<unsigned>::max() ||
      (profile != DK_PAGE_PROFILE_MADINAH_1441_V1 &&
       profile != DK_PAGE_PROFILE_MADINAH_1405_V1)) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  try {
    Blob blob{hb_blob_create(static_cast<const char*>(font_data),
                             static_cast<unsigned>(font_size),
                             HB_MEMORY_MODE_DUPLICATE, nullptr, nullptr)};
    if (!blob || hb_blob_get_length(blob.get()) != font_size) {
      return DK_STATUS_OUT_OF_MEMORY;
    }
    return finish_engine(std::move(blob), profile, out_engine);
  } catch (const std::bad_alloc&) {
    return DK_STATUS_OUT_OF_MEMORY;
  } catch (...) {
    return DK_STATUS_INTERNAL_ERROR;
  }
}

void dk_engine_destroy(dk_engine_t* engine) { delete engine; }

uint32_t dk_engine_upem(const dk_engine_t* engine) {
  return engine ? engine->upem : 0;
}

dk_status_t dk_engine_shape_line_v1(const dk_engine_t* engine,
                                    const dk_line_request_v1_t* request,
                                    dk_line_t** out_line) {
  if (!out_line) return DK_STATUS_INVALID_ARGUMENT;
  *out_line = nullptr;
  if (!engine || !request ||
      request->struct_size < DK_LINE_REQUEST_V1_SIZE || request->flags != 0 ||
      !request->text || request->text_length == 0 ||
      request->text_length >
          static_cast<uint64_t>(std::numeric_limits<int>::max()) ||
      request->target_width < 0 ||
      (engine->profile == DK_PAGE_PROFILE_MADINAH_1405_V1 &&
       request->target_width != 0)) {
    return DK_STATUS_INVALID_ARGUMENT;
  }

  try {
    Font font = create_font(engine->face.get(), engine->upem);
    Buffer buffer{hb_buffer_create()};
    if (!font || !buffer) return DK_STATUS_OUT_OF_MEMORY;

    const auto text_length = static_cast<int>(request->text_length);
    hb_buffer_add_utf16(buffer.get(), request->text, text_length, 0,
                        text_length);
    if (!hb_buffer_allocation_successful(buffer.get())) {
      return DK_STATUS_OUT_OF_MEMORY;
    }
    hb_buffer_set_direction(buffer.get(), HB_DIRECTION_RTL);
    hb_buffer_set_script(buffer.get(), HB_SCRIPT_ARABIC);
    hb_buffer_set_language(buffer.get(), hb_language_from_string("ar", -1));
    hb_buffer_set_cluster_level(
        buffer.get(), HB_BUFFER_CLUSTER_LEVEL_MONOTONE_GRAPHEMES);
    FontInstances instances;
    instances.attach(font.get());
    if (request->target_width > 0) {
      const auto target = static_cast<float>(request->target_width);
      float advance = 0, value = 0;
      hb_tag_t axis = HB_TAG_NONE;
      if (!hb_shape_justify(font.get(), buffer.get(), nullptr, 0, nullptr,
                            target, target, &advance, &axis, &value)) {
        return DK_STATUS_SHAPING_FAILED;
      }
    } else {
      hb_shape(font.get(), buffer.get(), nullptr, 0);
    }
    if (!hb_buffer_allocation_successful(buffer.get())) {
      return DK_STATUS_OUT_OF_MEMORY;
    }

    unsigned info_count = 0;
    unsigned position_count = 0;
    const hb_glyph_info_t* infos =
        hb_buffer_get_glyph_infos(buffer.get(), &info_count);
    const hb_glyph_position_t* positions =
        hb_buffer_get_glyph_positions(buffer.get(), &position_count);
    if (!infos || !positions || info_count == 0 ||
        info_count != position_count ||
        hb_buffer_get_content_type(buffer.get()) !=
            HB_BUFFER_CONTENT_TYPE_GLYPHS) {
      return DK_STATUS_SHAPING_FAILED;
    }

    auto line = std::make_unique<dk_line>();
    line->glyphs.reserve(info_count);
    for (unsigned index = 0; index < info_count; ++index) {
      const auto tatweels = FontInstances::tatweels(font.get(), infos[index]);
      if (!std::isfinite(tatweels.left) ||
          !std::isfinite(tatweels.right) ||
          std::abs(tatweels.left) > 1.0 ||
          std::abs(tatweels.right) > 1.0) {
        return DK_STATUS_SHAPING_FAILED;
      }
      line->glyphs.push_back({
          infos[index].codepoint,
          infos[index].cluster,
          positions[index].x_advance,
          positions[index].y_advance,
          positions[index].x_offset,
          positions[index].y_offset,
          tatweels.left,
          tatweels.right,
      });
      line->width += positions[index].x_advance;
    }
    *out_line = line.release();
    return DK_STATUS_OK;
  } catch (const std::bad_alloc&) {
    return DK_STATUS_OUT_OF_MEMORY;
  } catch (...) {
    return DK_STATUS_INTERNAL_ERROR;
  }
}

void dk_line_destroy(dk_line_t* line) { delete line; }

dk_status_t dk_line_get_metrics_v1(const dk_line_t* line,
                                   dk_line_metrics_v1_t* out_metrics) {
  if (!prepare_output(out_metrics, DK_LINE_METRICS_V1_SIZE)) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  if (!line) return DK_STATUS_INVALID_ARGUMENT;
  out_metrics->flags = 0;
  out_metrics->width = line->width;
  out_metrics->glyph_count = line->glyphs.size();
  return DK_STATUS_OK;
}

dk_status_t dk_line_get_glyph_v1(const dk_line_t* line, size_t glyph_index,
                                 dk_glyph_v1_t* out_glyph) {
  if (!prepare_output(out_glyph, DK_GLYPH_V1_SIZE)) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  if (!line || glyph_index >= line->glyphs.size()) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  const auto& glyph = line->glyphs[glyph_index];
  out_glyph->glyph_id = glyph.glyph_id;
  out_glyph->cluster = glyph.cluster;
  out_glyph->flags = 0;
  out_glyph->x_advance = glyph.x_advance;
  out_glyph->y_advance = glyph.y_advance;
  out_glyph->x_offset = glyph.x_offset;
  out_glyph->y_offset = glyph.y_offset;
  out_glyph->left_tatweel = glyph.left_tatweel;
  out_glyph->right_tatweel = glyph.right_tatweel;
  return DK_STATUS_OK;
}

dk_status_t dk_engine_shape_page_utf16_v1(
    const dk_engine_t* engine, const dk_page_options_v1_t* options,
    const dk_page_line_input_v1_t* lines, size_t line_count,
    dk_page_t** out_page) {
  if (!out_page) return DK_STATUS_INVALID_ARGUMENT;
  *out_page = nullptr;
  if (!engine || !lines || !valid_page_options(*engine, options, line_count)) {
    return DK_STATUS_INVALID_ARGUMENT;
  }

  try {
    std::vector<dk::LineToJustify> page_lines;
    std::vector<dk_page_line_input_v1_t> inputs;
    page_lines.reserve(line_count);
    inputs.reserve(line_count);
    for (size_t index = 0; index < line_count; ++index) {
      dk_page_line_input_v1_t input{};
      read_page_line(lines, options->line_stride, index, &input);
      if (!valid_page_line(input, options->line_stride,
                           options->page_width)) {
        return DK_STATUS_INVALID_ARGUMENT;
      }
      const auto text_length = static_cast<size_t>(input.text_length);
      dk::TextString text;
      text.reserve(text_length);
      for (size_t unit = 0; unit < text_length; ++unit) {
        text.push_back(static_cast<char16_t>(input.text[unit]));
      }
      page_lines.push_back({
          std::move(text),
          input.desired_width,
          to_alignment(input.alignment),
          to_line_type(input.role),
          (input.flags & DK_PAGE_LINE_FLAG_ALTERNATE_BASMALA) != 0,
      });
      inputs.push_back(input);
    }

    RuntimeFeatureProvider provider(*engine);
    dk::justify::FeatureJustifier justifier(provider);
    constexpr dk::JustOption profile{dk::JustType::Experimental,
                                     dk::JustStyle::SameSizeByPage,
                                     dk::ShrinkType::None};
    auto layout = justifier.justifyPage(
        1.0, options->page_width, page_lines, true, false,
        HB_BUFFER_CLUSTER_LEVEL_MONOTONE_CHARACTERS, profile,
        engine->profile == DK_PAGE_PROFILE_MADINAH_1405_V1 ? "oldmadinah" : "newmadinah");
    if (layout.size() != line_count) return DK_STATUS_SHAPING_FAILED;

    auto page = std::make_unique<dk_page>();
    page->lines.reserve(line_count);
    for (size_t line_index = 0; line_index < line_count; ++line_index) {
      const auto& source = layout[line_index];
      const auto& input = inputs[line_index];
      if (source.glyphs.empty() || source.currentLineWidth <= 0 ||
          source.desiredLineWidth != input.desired_width ||
          source.type != to_line_type(input.role) ||
          !std::isfinite(source.fontSize) || source.fontSize <= 0 ||
          !std::isfinite(source.xscale) || source.xscale <= 0) {
        return DK_STATUS_SHAPING_FAILED;
      }

      dk_page_line_result result;
      result.flags = input.flags;
      result.role = input.role;
      result.alignment = input.alignment;
      result.desired_width = source.desiredLineWidth;
      result.font_scale = engine->profile == DK_PAGE_PROFILE_MADINAH_1405_V1 &&
                                  input.role != DK_PAGE_LINE_ROLE_ORDINARY
                              ? 0.9 : source.fontSize;
      result.x_scale = source.xscale;
      result.glyphs.reserve(source.glyphs.size());
      const double glyph_scale = result.font_scale;
      for (const auto& glyph : source.glyphs) {
        if (!valid_page_glyph(*engine, glyph, input.text_length)) {
          return DK_STATUS_SHAPING_FAILED;
        }
        const double x_advance = glyph.x_advance * glyph_scale;
        if (!std::isfinite(x_advance)) return DK_STATUS_SHAPING_FAILED;
        result.final_width += x_advance;
        result.glyphs.push_back({
            static_cast<uint32_t>(glyph.codepoint),
            static_cast<uint32_t>(glyph.cluster),
            x_advance,
            glyph.y_advance * glyph_scale,
            glyph.x_offset * glyph_scale,
            glyph.y_offset * glyph_scale,
            glyph.parameters.lefttatweel,
            glyph.parameters.righttatweel,
        });
      }
      result.x_origin =
          input.alignment == DK_PAGE_ALIGNMENT_DISTRIBUTE
              ? 0
              : (options->page_width - result.final_width) / 2.0;
      page->lines.push_back(std::move(result));
    }
    *out_page = page.release();
    return DK_STATUS_OK;
  } catch (const std::bad_alloc&) {
    return DK_STATUS_OUT_OF_MEMORY;
  } catch (const std::overflow_error&) {
    return DK_STATUS_SHAPING_FAILED;
  } catch (...) {
    return DK_STATUS_INTERNAL_ERROR;
  }
}

void dk_page_destroy(dk_page_t* page) { delete page; }

size_t dk_page_line_count(const dk_page_t* page) {
  return page ? page->lines.size() : 0;
}

dk_status_t dk_page_get_line_v1(const dk_page_t* page, size_t line_index,
                                dk_page_line_v1_t* out_line) {
  if (!prepare_output(out_line, DK_PAGE_LINE_V1_SIZE)) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  if (!page || line_index >= page->lines.size()) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  const auto& line = page->lines[line_index];
  out_line->flags = line.flags;
  out_line->role = line.role;
  out_line->alignment = line.alignment;
  out_line->x_origin = line.x_origin;
  out_line->desired_width = line.desired_width;
  out_line->final_width = line.final_width;
  out_line->font_scale = line.font_scale;
  out_line->x_scale = line.x_scale;
  out_line->glyph_count = static_cast<uint64_t>(line.glyphs.size());
  return DK_STATUS_OK;
}

dk_status_t dk_page_get_glyph_v1(const dk_page_t* page, size_t line_index,
                                 size_t glyph_index,
                                 dk_page_glyph_v1_t* out_glyph) {
  if (!prepare_output(out_glyph, DK_PAGE_GLYPH_V1_SIZE)) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  if (!page || line_index >= page->lines.size() ||
      glyph_index >= page->lines[line_index].glyphs.size()) {
    return DK_STATUS_INVALID_ARGUMENT;
  }
  const auto& glyph = page->lines[line_index].glyphs[glyph_index];
  out_glyph->glyph_id = glyph.glyph_id;
  out_glyph->cluster = glyph.cluster;
  out_glyph->flags = 0;
  out_glyph->x_advance = glyph.x_advance;
  out_glyph->y_advance = glyph.y_advance;
  out_glyph->x_offset = glyph.x_offset;
  out_glyph->y_offset = glyph.y_offset;
  out_glyph->left_tatweel = glyph.left_tatweel;
  out_glyph->right_tatweel = glyph.right_tatweel;
  return DK_STATUS_OK;
}

dk_status_t dk_engine_emit_glyph_outline_v1(
    const dk_engine_t* engine, const dk_glyph_variant_v1_t* variant,
    const dk_path_sink_v1_t* sink) {
  if (!engine || !variant ||
      variant->struct_size < DK_GLYPH_VARIANT_V1_SIZE ||
      variant->flags != 0 || !valid_sink(sink) ||
      !std::isfinite(variant->left_tatweel) ||
      !std::isfinite(variant->right_tatweel) ||
      std::abs(variant->left_tatweel) > 1.0 ||
      std::abs(variant->right_tatweel) > 1.0 ||
      variant->glyph_id >= engine->glyph_count ||
      (engine->profile == DK_PAGE_PROFILE_MADINAH_1405_V1 &&
       (variant->left_tatweel != 0 || variant->right_tatweel != 0))) {
    return DK_STATUS_INVALID_ARGUMENT;
  }

  try {
    Font font = create_font(engine->face.get(), engine->upem);
    if (!font) return DK_STATUS_OUT_OF_MEMORY;
    const int coordinates[] = {
        static_cast<int>(std::lround(variant->left_tatweel * 16384.0)),
        static_cast<int>(std::lround(variant->right_tatweel * 16384.0)),
    };
    if (engine->profile == DK_PAGE_PROFILE_MADINAH_1441_V1) {
      hb_font_set_var_coords_normalized(font.get(), coordinates, 2);
    }
    DrawContext context{sink};
    hb_font_draw_glyph(font.get(), variant->glyph_id, draw_functions(),
                       &context);
    return context.status;
  } catch (const std::bad_alloc&) {
    return DK_STATUS_OUT_OF_MEMORY;
  } catch (...) {
    return DK_STATUS_INTERNAL_ERROR;
  }
}

}  // extern "C"
