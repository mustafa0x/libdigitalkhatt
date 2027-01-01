#include <digitalkhatt/engine.h>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

using Engine = std::unique_ptr<dk_engine_t, decltype(&dk_engine_destroy)>;
using Page = std::unique_ptr<dk_page_t, decltype(&dk_page_destroy)>;

constexpr dk_page_options_v1_t kOptions{DK_PAGE_OPTIONS_V1_SIZE,
    DK_PAGE_PROFILE_MADINAH_1441_V1, 0, 17000, sizeof(dk_page_line_input_v1_t)};

// FNV-1a over little-endian u32s: glyph count then (ID, UTF-16 cluster,
// LTAT 16.16, RTAT 16.16) for each line of the rc.3 reference render.
constexpr std::array kExpected{
    std::pair{1u, UINT64_C(0x9e3f97a27de7d797)},
    std::pair{2u, UINT64_C(0xab80e536cf4ffe8c)},
    // Still fails with the positioning fix alone: stretch selection differs.
    std::pair{12u, UINT64_C(0x12d9dc5299d0a486)},
    std::pair{187u, UINT64_C(0xa13a3eda2ae5d51f)},
    std::pair{442u, UINT64_C(0xf05d2a91a1e959ef)},
    std::pair{604u, UINT64_C(0x3a96b96090dd6a33)},
};

void mix(uint64_t& digest, uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) {
    digest ^= value & 0xffu;
    digest *= UINT64_C(1099511628211);
    value >>= 8;
  }
}

uint32_t read_le(std::istream& in, unsigned bytes = 4) {
  uint32_t value = 0;
  for (unsigned i = 0; i < bytes; ++i) {
    const auto byte = in.get();
    require(byte != EOF, "truncated corpus");
    value |= static_cast<uint32_t>(byte) << (8 * i);
  }
  return value;
}

Page shape(dk_engine_t* engine, const dk_page_line_input_v1_t* lines, size_t count) {
  dk_page_t* raw = nullptr;
  require(dk_engine_shape_page_utf16_v1(engine, &kOptions, lines, count, &raw) ==
              DK_STATUS_OK, "shape 1441 page");
  Page page{raw, dk_page_destroy};
  require(dk_page_line_count(page.get()) == count, "1441 line count");
  return page;
}

dk_page_line_v1_t line_info(const dk_page_t* page, size_t index) {
  dk_page_line_v1_t line{};
  line.struct_size = DK_PAGE_LINE_V1_SIZE;
  require(dk_page_get_line_v1(page, index, &line) == DK_STATUS_OK, "read 1441 line");
  return line;
}

void check_basmala(const dk_page_line_v1_t& line, double expected_width) {
  // The broken engine returned the same glyph IDs and tatweels but used
  // unvaried anchors: several elongated outlines overlapped their neighbors.
  require(line.role == DK_PAGE_LINE_ROLE_BASMALA &&
          std::abs(line.final_width / line.font_scale - expected_width) < 10,
          "1441 basmala positioned design width");
}

void check_public_basmala(dk_engine_t* engine) {
  constexpr char16_t text[] = u"بِسْمِ ٱللَّهِ ٱلرَّحْمَٰنِ ٱلرَّحِيمِ";
  const dk_page_line_input_v1_t input{DK_PAGE_LINE_INPUT_V1_SIZE, 0,
      reinterpret_cast<const uint16_t*>(text), std::size(text) - 1, 7496,
      DK_PAGE_LINE_ROLE_BASMALA, DK_PAGE_ALIGNMENT_CENTER};
  auto page = shape(engine, &input, 1);
  // Public workflow fixture. Width in design units from rc.3, rounded.
  const auto line = line_info(page.get(), 0);
  check_basmala(line, 11448);
  dk_page_glyph_v1_t mark{};
  mark.struct_size = DK_PAGE_GLYPH_V1_SIZE;
  require(dk_page_get_glyph_v1(page.get(), 0, 4, &mark) == DK_STATUS_OK &&
          mark.glyph_id == 49 && mark.cluster == 3 &&
          std::abs(mark.x_offset / line.font_scale - 2056) < 3 &&
          std::abs(mark.y_offset / line.font_scale - 651) < 3,
          "1441 basmala mark follows the stretched anchor");
}

void check_corpus(dk_engine_t* engine, const char* path) {
  std::ifstream corpus(path, std::ios::binary);
  require(read_le(corpus) == 0x31434b44 && read_le(corpus) == 1 &&
          read_le(corpus) == 604 && read_le(corpus) == 17000 &&
          read_le(corpus) == 16659, "1441 corpus header");

  auto expected = kExpected.begin();
  for (unsigned number = 1; number <= 604; ++number) {
    require(read_le(corpus) == number, "1441 corpus page number");
    const auto count = read_le(corpus);
    require(count == (number <= 2 ? 8u : 15u), "1441 corpus line count");
    std::vector<dk_page_line_input_v1_t> inputs(count);
    std::vector<std::vector<uint16_t>> texts(count);
    for (size_t i = 0; i < count; ++i) {
      auto& input = inputs[i];
      input.struct_size = DK_PAGE_LINE_INPUT_V1_SIZE;
      input.flags = read_le(corpus);
      input.role = read_le(corpus);
      input.alignment = read_le(corpus);
      input.desired_width = static_cast<int32_t>(read_le(corpus));
      input.text_length = read_le(corpus);
      require(input.text_length > 0 && input.text_length <= 4096, "1441 text length");
      for (size_t j = 0; j < input.text_length; ++j)
        texts[i].push_back(static_cast<uint16_t>(read_le(corpus, 2)));
      input.text = texts[i].data();
    }
    if (number != expected->first) continue;

    const auto page = shape(engine, inputs.data(), inputs.size());
    uint64_t digest = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < count; ++i) {
      const auto line = line_info(page.get(), i);
      mix(digest, static_cast<uint32_t>(line.glyph_count));
      for (size_t j = 0; j < line.glyph_count; ++j) {
        dk_page_glyph_v1_t glyph{};
        glyph.struct_size = DK_PAGE_GLYPH_V1_SIZE;
        require(dk_page_get_glyph_v1(page.get(), i, j, &glyph) == DK_STATUS_OK,
                "read 1441 glyph");
        mix(digest, glyph.glyph_id);
        mix(digest, glyph.cluster);
        mix(digest, static_cast<uint32_t>(std::llround(glyph.left_tatweel * 65536)));
        mix(digest, static_cast<uint32_t>(std::llround(glyph.right_tatweel * 65536)));
      }
    }
    if (digest != expected->second) {
      std::cerr << "Page " << number << " glyph digest: expected "
                << std::hex << expected->second << ", got " << digest << '\n';
      throw std::runtime_error("1441 glyph sequence or tatweel differs from rc.3");
    }
    // The page-2 basmala uses the same form as the later basmala lines in this sample.
    if (number == 2) check_basmala(line_info(page.get(), 1), 11077);
    ++expected;
  }
  require(expected == kExpected.end(), "1441 samples missing");
}

}  // namespace

int main(int argc, char** argv) {
  try {
    require(argc == 2 || argc == 3, "expected font path and optional DKC corpus path");
    std::ifstream font(argv[1], std::ios::binary);
    const std::vector<char> bytes{std::istreambuf_iterator<char>{font}, {}};
    dk_engine_t* raw = nullptr;
    require(dk_engine_create_from_memory_for_profile_v1(bytes.data(), bytes.size(),
                DK_PAGE_PROFILE_MADINAH_1441_V1, &raw) == DK_STATUS_OK,
            "load 1441 runtime font");
    Engine engine{raw, dk_engine_destroy};
    if (argc == 3) check_corpus(engine.get(), argv[2]);
    else check_public_basmala(engine.get());
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
