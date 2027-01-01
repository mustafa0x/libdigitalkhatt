#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <mutex>
#include <optional>
#include <vector>

#include "FeatureJustifierInternal.h"
#include "OldMadinahGlyphs.h"

// Keep separate operations at half-pixel boundaries, as in the proof fitter.
#if defined(__clang__)
#pragma clang fp contract(off)
#endif

namespace digitalkhatt::justify {
namespace {
using std::max;
using std::min;
using std::vector;

struct Point {
  float x, y;
};
struct Box {
  double l = 1e9, b = 1e9, r = -1e9, t = -1e9;
};
struct Span {
  int y, left, right;
};
struct Outline {
  Box box;
  vector<Point> points;
  vector<int> ends;

  void add(float x, float y) {
    double u = std::round(x * 10000.) / 10000., v = std::round(y * 10000.) / 10000.;
    box = {min(box.l, u), min(box.b, v), max(box.r, u), max(box.t, v)};
    points.push_back({float(u), float(v)});
  }
};

Outline outline(hb_font_t* font, int gid) {
  static auto pen = [] {
    auto* f = hb_draw_funcs_create();
    auto line = [](hb_draw_funcs_t*, void* p, hb_draw_state_t*, float x, float y, void*) {
      static_cast<Outline*>(p)->add(x, y);
    };
    hb_draw_funcs_set_move_to_func(f, line, nullptr, nullptr);
    hb_draw_funcs_set_line_to_func(
        f,
        [](hb_draw_funcs_t*, void* p, hb_draw_state_t* s, float x, float y, void*) {
          auto& o = *static_cast<Outline*>(p);
          o.add(s->current_x, s->current_y);
          o.add(x, y);
          o.add(x, y);
        },
        nullptr, nullptr);
    hb_draw_funcs_set_cubic_to_func(
        f,
        [](hb_draw_funcs_t*, void* p, hb_draw_state_t*, float a, float b, float c, float d, float x, float y, void*) {
          auto& o = *static_cast<Outline*>(p);
          o.add(a, b);
          o.add(c, d);
          o.add(x, y);
        },
        nullptr, nullptr);
    hb_draw_funcs_set_close_path_func(
        f,
        [](hb_draw_funcs_t*, void* p, hb_draw_state_t*, void*) {
          auto& o = *static_cast<Outline*>(p);
          o.ends.push_back(o.points.size());
        },
        nullptr, nullptr);
    hb_draw_funcs_make_immutable(f);
    return f;
  }();
  Outline out;
  hb_font_draw_glyph(font, gid, pen, &out);
  return out;
}

Point mid(Point a, Point b) { return {(a.x + b.x) * .5f, (a.y + b.y) * .5f}; }

// The paper proofs threshold a 17 x 15 subpixel grid per four font units.
// Store only occupied runs; padding is applied when comparing two glyphs.
struct Raster {
  int left, top;
  vector<vector<std::pair<int, int>>> rows;

  void edge(Point a, Point b) {
    int x = int(a.x * 17), y = int(a.y * 15), u = int(b.x * 17), v = int(b.y * 15);
    int sign = y < v ? 1 : -1;
    if (y > v) {
      std::swap(y, v);
      std::swap(x, u);
    }
    for (int i = y; i < v; ++i) rows[i].emplace_back(x + ((u - x) * (i - y) + (u > x ? v - y - 1 : 0)) / (v - y), sign);
  }

  void cubic(Point a, Point b, Point c, Point d, int depth = 0) {
    if (depth == 10 || max({fabs(a.x - b.x), fabs(a.y - b.y), fabs(c.x - d.x), fabs(c.y - d.y)}) < .3) {
      edge(a, d);
      return;
    }
    Point e = mid(a, b), f = mid(b, c), g = mid(c, d), h = mid(e, f), j = mid(f, g), k = mid(h, j);
    cubic(a, e, h, k, depth + 1);
    cubic(k, j, g, d, depth + 1);
  }

  vector<Span> mask(const Outline& o) {
    left = int(floor(o.box.l / 4)) - 9;
    top = int(floor(o.box.t / 4)) + 10;
    rows.resize((top - int(floor(o.box.b / 4)) + 9) * 15);
    auto point = [&](int i) {
      auto p = o.points[i];
      return Point{p.x * .25f - left, top - p.y * .25f};
    };
    int start = 0;
    for (int end : o.ends) {
      for (int i = start; i + 3 < end; i += 3) cubic(point(i), point(i + 1), point(i + 2), point(i + 3));
      edge(point(end - 1), point(start));
      start = end;
    }
    vector<Span> ink;
    vector<int> coverage(int(floor(o.box.r / 4)) - left + 10);
    for (int y = 0; y < int(rows.size()); ++y) {
      auto& row = rows[y];
      std::sort(row.begin(), row.end());
      int winding = 0, begin = 0;
      for (auto [x, sign] : row) {
        if (!winding) begin = x;
        winding += sign;
        if (!winding)
          for (int i = begin / 17; i <= x / 17; ++i) coverage[i] += min(x, 17 * i + 17) - max(begin, 17 * i);
      }
      if (y % 15 != 14) continue;
      for (int i = 0; i < int(coverage.size()); ++i) {
        if (coverage[i] < 56) continue;
        int a = i;
        while (coverage[i + 1] >= 56) ++i;
        ink.push_back({top - 1 - y / 15, left + a, left + i});
      }
      std::fill(coverage.begin(), coverage.end(), 0);
    }
    return ink;
  }
};

int rounded(double x) { return int(std::nearbyint(x)); }

struct Glyph {
  int source;
  std::once_flag ready;
  Box box;
  vector<Span> ink;
};

struct Inventory {
  vector<Glyph> glyphs;
  explicit Inventory(hb_face_t* face) : glyphs(hb_face_get_glyph_count(face)) {
    int index = 0;
    for (auto& g : glyphs) g.source = index++;
    for (bool shortened : {false, true}) {
      auto tag = shortened ? HB_TAG('D', 'K', 's', 'j') : HB_TAG('D', 'K', 's', 'r');
      auto* table = hb_face_reference_table(face, tag);
      unsigned length;
      auto* p = reinterpret_cast<const unsigned char*>(hb_blob_get_data(table, &length));
      unsigned stride = shortened ? 6 : 4;
      for (unsigned i = stride - 2; i + stride <= length; i += stride) {
        int gid = p[i] * 256 + p[i + 1], source = p[i + 2] * 256 + p[i + 3];
        if (shortened) std::swap(gid, source);
        if (gid < glyphs.size() && source < glyphs.size()) glyphs[gid].source = glyphs[source].source;
      }
      hb_blob_destroy(table);
    }
  }

  const Glyph& get(hb_font_t* font, int gid) {
    auto& g = glyphs[gid];
    std::call_once(g.ready, [&] {
      auto o = outline(font, gid);
      g.box = o.box;
      if (!o.points.empty()) g.ink = Raster{}.mask(o);
    });
    return g;
  }
};

constexpr auto books = [] {
  std::array<int, om::firstBook> result{};
  int id = om::firstBook;
  for (int g : om::originals) {
    result[g] = id;
    id += 2;
  }
  return result;
}();

int book(int g) { return g < om::firstBook ? books[g] : 0; }
bool in(int g, int low, int high) { return low <= g && g <= high; }
bool oneOf(int g, std::initializer_list<int> values) {
  return std::find(values.begin(), values.end(), g) != values.end();
}
bool taTooth(int g) { return oneOf(g, om::taTeeth); }
int fullVowel(int g) {
  for (int id : om::fullVowels)
    if (g == id || g == book(id) + 1) return book(id);
  return 0;
}
bool stop(int g) { return oneOf(g, om::stops); }
bool hamza(int g) { return oneOf(g, om::hamzas); }
bool fatha(int g) { return oneOf(g, om::fathas); }
bool slash(int g) {
  if (in(g, om::firstBook, om::lastSign)) g = om::originals[(g - om::firstBook) / 2];
  return fatha(g) || g == om::fathatan || g == om::fathatanidgham;
}
bool upper(int g) { return fatha(g) || oneOf(g, om::upperMarks); }
bool ordinary(int g) { return fatha(g) || oneOf(g, om::ordinaryMarks); }
bool protect(int g) { return (book(g) && !ordinary(g)) || stop(g) || in(g, om::inclination, om::lastSign) || g == om::rubelhizb || g == om::placeofsajdah; }

int lift(int g, double y) {
  if (slash(g)) return rounded(max(0., min({210., max(45., 505 - .56 * y), 990 - y})));
  if (oneOf(g, om::raisedMarks)) {
    int target = g == om::damma ? 333 : g == om::shadda ? 322 : g == om::sukun || g == om::headkhah ? 371 : 370;
    return rounded(max(0., min({165., max(30., target - .4 * y), 920 - y})));
  }
  if (oneOf(g, om::lowerVowels)) return rounded(std::clamp((-235 - y) * .7, -70., 0.));
  if (g == om::onedotdown || g == om::twodotsdown) return g == om::onedotdown ? -48 : -70;
  if (oneOf(g, om::upperDots)) return rounded(std::clamp(243 - .46 * y, 0., 55.));
  if (hamza(g)) return -16;
  switch (g) {
    case om::maddahabove:
      return 45;
    case om::smallhighroundedzero:
    case om::smalllowmeem:
      return 50;
    case om::rectangularzero:
      return 35;
    case om::wasla:
      return 66;
    case om::meemiqlab:
      return 90;
    case om::hamzabelow:
      return -22;
    case om::smallyeh:
    case om::smallhighyeh:
      return -50;
    case om::smallalef:
    case om::smallalef_joined:
    case om::smallalef_replacement:
      return 20;
    default:
      return 0;
  }
}

double fathaSpan(int g, double w) {
  if (oneOf(g, om::noonSpan))
    return min(925., max(.48 * w, 1.25 * w - 835));
  if (oneOf(g, om::bowlSpan))
    return min(750., 385 + .54 * max(0., w - 830));
  if (oneOf(g, om::kafSpan))
    return min(920., 385 + .67 * max(0., w - 935));
  if (oneOf(g, om::joinSpan))
    return min(700., 336 + .51 * (w - 555));
  return 0;
}

struct Offset {
  int x, y;
};
std::optional<Offset> dagger(int g, int base) {
  if (g == om::smallalef_isol) {
    switch (base) {
      case om::dal_isol:
        return Offset{-125, 215};
      case om::dal_fina:
      case om::dal_fina_afterlam:
        return Offset{-45, 259};
      case om::reh_isol:
        return Offset{85, 225};
      case om::reh_fina:
      case om::reh_fina_afterbehshape:
      case om::reh_fina_afterseen:
        return Offset{155, 183};
      case om::waw_isol:
        return Offset{63, 230};
      case om::waw_fina:
        return Offset{72, 172};
    }
  } else if (g == om::smallalef_replacement) {
    switch (base) {
      case om::alefmaksura_isol:
        return Offset{125, 330};
      case om::yehshape_fina_ii:
        return Offset{150, 135};
      case om::yehshape_fina_ii_expa:
        return Offset{185, 140};
      case om::waw_fina:
        return Offset{275, 350};
    }
  }
  return {};
}

int sukunBottom(int g, double top, int previous, int dot, bool right, bool left) {
  if (oneOf(g, om::meemBases)) {
    if (oneOf(previous, om::beforeMeem)) return 585;
    return right ? 425 : 555;
  }
  if (oneOf(g, om::initialMeem)) return right ? 510 : 600;
  if (g == om::waw_fina) return right ? 430 : 625;
  if (g == om::reh_isol || g == om::waw_isol) return dot == om::onedotup ? 700 : right ? 505 : 645;
  if (oneOf(g, om::finalReh)) return dot == om::onedotup ? 665 : right ? 550 : 590;
  if (g == om::yehshape_fina_ii) return 360;
  if (oneOf(g, om::seenBases)) return dot == om::three_dots ? 725 : 550;
  if (g == om::lam_init_lam_hah) return 790;
  if (oneOf(g, om::lamBases)) return 750;
  if (oneOf(g, om::tahBases)) return dot == om::onedotup ? 795 : 755;
  if (oneOf(g, om::behFinals)) return dot == om::twodotsup ? 635 : 555;
  if (oneOf(g, om::behMedials)) {
    if (dot == om::twodotsdown) {
      if (right && (previous == om::lam_init || previous == om::lam_medi)) return max(375, rounded(top + 96));
      if (right) return 645;
      return left && top < 270 ? 480 : 635;
    }
    if (dot == om::twodotsup || (dot == om::onedotdown && left)) return 680;
    if (dot != om::three_dots) return 615;
  }
  return 0;
}

bool near(const vector<Span>& a, const vector<Span>& b, int dx, int dy, int pad) {
  size_t start = 0;
  for (auto s : a) {
    while (start < b.size() && b[start].y + dy > s.y + pad) ++start;
    for (size_t j = start; j < b.size() && b[j].y + dy >= s.y - pad; ++j)
      if (s.left <= b[j].right + dx + pad && s.right >= b[j].left + dx - pad) return true;
  }
  return false;
}

// For separated masks the closest pixels are on the boundary. Horizontal runs
// give the same distance without expanding the masks into edge point clouds.
double inkGap(const vector<Span>& a, const vector<Span>& b, int dx, int dy) {
  double best = INFINITY;
  for (auto s : a) {
    for (auto t : b) {
      double y = 4 * (s.y - t.y) - dy;
      if (y * y >= best) continue;
      double x = max({0, 4 * (s.left - t.right) - dx, 4 * (t.left - s.right) + dx});
      best = min(best, x * x + y * y);
    }
  }
  return std::sqrt(best);
}

struct Placement {
  int id;
  double x, y;
  Box box;
};

struct Item {
  GlyphLayoutInfo* output;
  int line, word;
  double scale;
  Placement pos;

  void apply(Placement p, int dx, int dy) {
    pos = p;
    output->codepoint = p.id;
    output->x_offset += dx;
    output->y_offset += dy;
  }
};

struct Job {
  double priority;
  int index, shift;
  std::optional<Offset> target;
};

struct DotPair {
  int index, previous, next = -1;
  bool eligible;
};

struct Promotion {
  int index, dy;
  Placement pos;
};

struct Choice {
  double gain;
  int dx, dy;
  Placement pos;
  std::optional<Promotion> vowel;
};

struct Fitter {
  hb_font_t* font;
  Inventory& inventory;
  vector<Item> items;
  vector<Job> jobs;
  vector<int> stacks;
  vector<DotPair> pairs;
  vector<vector<int>> vowels;
  vector<std::pair<int, double>> strokes;
  vector<bool> protectedWords;
  vector<int> neighbours;
  vector<int> starts;

  const Glyph& glyph(int gid) { return inventory.get(font, gid); }

  Placement at(int gid, double x, double y, double s) {
    auto [l, b, r, t] = glyph(gid).box;
    return {gid, x, y, {x + s * l, y + s * b, x + s * r, y + s * t}};
  }

  int sukun(const vector<GlyphLayoutInfo>& row, int j, double s) {
    struct Letter {
      int index, id;
      double top;
    };
    auto letter = [&](int start, int step) -> Letter {
      for (int i = start; i >= 0 && i < int(row.size()); i += step) {
        int g = row[i].codepoint;
        if (g == om::space) break;
        if (!book(g) && !stop(g) && !glyph(g).ink.empty())
          return {i, glyph(g).source, row[i].y_offset * s / s + glyph(g).box.t};
      }
      return {-1, 0, 0};
    };
    auto base = letter(j - 1, -1);
    if (!base.id) return 0;
    auto prev = letter(base.index - 1, -1);
    return sukunBottom(base.id, base.top, prev.id, row[base.index + 1].codepoint, prev.top > 530,
                       letter(j + 1, 1).top > 530);
  }

  void collect(LineLayoutInfo& line, int n) {
    starts.push_back(items.size());
    protectedWords.push_back(false);
    double s = line.type == LineType::Line ? line.fontSize : .9;
    double pen = 0, baseLeft = 0;
    int base = 0, previous = 0, dots = -1, previousDots = -1;
    auto& row = line.glyphs;
    for (int j = 0; j < row.size(); ++j) {
      auto& out = row[j];
      pen -= out.x_advance * s;
      int g = out.codepoint;
      if (g == om::space) {
        protectedWords.push_back(false);
        previous = base = 0;
        previousDots = dots = -1;
      }
      const auto& shape = glyph(g);
      if (shape.ink.empty()) continue;
      // Preserve the scaled pen arithmetic: half-pixel ties change collision decisions.
      double u = (pen + out.x_offset * s) / s, v = out.y_offset * s / s;
      int i = items.size();
      items.push_back({&out, n, int(protectedWords.size()) - 1, s, at(g, s * u, -1800 * n + s * v, s)});
      if (protect(g)) protectedWords.back() = true;
      std::optional<Offset> target;
      if (auto goal = dagger(g, inventory.glyphs[base].source)) {
        auto box = glyph(book(g)).box;
        target = Offset{std::clamp(rounded(baseLeft + goal->x - u - box.l), -110, 110), rounded(goal->y - v - box.b)};
      }
      if (fatha(g) && base) {
        auto& letter = glyph(base);
        double span = fathaSpan(letter.source, letter.box.r - letter.box.l);
        if (span >= 360) strokes.emplace_back(i, span);
      } else if (!ordinary(g)) {
        previousDots = dots;
        dots = -1;
        previous = base;
        base = g;
        baseLeft = u + shape.box.l;
      }
      if (!book(g) && !stop(g)) continue;
      if (g == om::twodotsup) {
        dots = pairs.size();
        if (previousDots >= 0) pairs[previousDots].next = dots;
        pairs.push_back({i, previousDots, -1, taTooth(inventory.glyphs[base].source)});
      }
      if (g == om::twodotsdown && oneOf(previous, om::waws) &&
          oneOf(inventory.glyphs[base].source, om::yaTeeth) && v + shape.box.b < -200)
        target = Offset{0, rounded(-128 - v - glyph(book(g)).box.b)};
      if (g == om::sukun || g == om::headkhah) {
        if (int goal = sukun(row, j, s)) target = Offset{0, rounded(goal - v - glyph(book(g)).box.b)};
      }
      double center = v + (shape.box.b + shape.box.t) / 2;
      jobs.push_back({std::abs(center - 120), i, lift(g, center), target});
      if ((g == om::shadda || hamza(g)) && center > 550 && j + 1 < row.size() && upper(row[j + 1].codepoint))
        stacks.push_back(i);
    }
  }

  void gather(int i, int count = 1, int radius = 360) {
    neighbours.clear();
    int n = items[i].line;
    int end = starts[min(n + 2, int(starts.size()) - 1)];
    for (int j = starts[max(0, n - 1)]; j < end; ++j) {
      if (j >= i && j < i + count) continue;
      auto b = items[j].pos.box;
      for (int k = i; k < i + count; ++k) {
        auto a = items[k].pos.box;
        if (b.r < a.l - radius || b.l > a.r + radius || b.t < a.b - 520 || b.b > a.t + 520) continue;
        neighbours.push_back(j);
        break;
      }
    }
  }

  bool blocked(int i, const Placement& p, int j, const Placement& q, int pad) {
    const auto& a = items[i];
    const auto& other = items[j];
    double s = a.scale;
    auto [l, b, r, t] = p.box;
    bool separate = a.word != other.word;
    double margin = (separate ? 65 : 36) * s;
    if (q.box.l > r + margin || q.box.b > t + margin || q.box.r < l - margin || q.box.t < b - margin) return false;
    return (separate && !(a.line != other.line && stop(p.id))) || s != other.scale ||
           near(glyph(p.id).ink, glyph(q.id).ink, rounded((q.x - p.x) / (4 * s)), rounded((q.y - p.y) / (4 * s)), pad);
  }

  std::optional<Placement> clear(int i, int gid, int dx, int dy, int pad) {
    const auto& a = items[i];
    double s = a.scale;
    auto p = at(gid, a.pos.x + s * dx, a.pos.y + s * dy, s);
    for (int j : neighbours)
      if (blocked(i, p, j, items[j].pos, pad)) return {};
    return p;
  }

  void fit(Job job) {
    auto [priority, i, move, target] = job;
    auto& item = items[i];
    int g = item.pos.id, pad = hamza(g) ? 4 : 8;
    gather(i);
    auto place = [&](int id, int x, int y) {
      auto p = clear(i, id, x, y, pad);
      if (p) item.apply(*p, x, y);
      return bool(p);
    };
    if (stop(g)) {
      if (place(g, 0, 0)) return;
      for (int y = 40; y <= 360; y += 40)
        if (place(g, 0, -y) || place(g, 0, y)) return;
      for (int y : {0, -60, -120})
        for (int x : {-48, 48, -96, 96, -144, 144})
          if (place(g, x, y)) return;
      return;
    }
    int step = move >= 0 ? 32 : -32;
    int small = book(g) + 1;
    for (int id : {book(g), small}) {
      if (target) {
        auto [x, y] = *target;
        if (place(id, x, y) || place(id, x, y + 36) || place(id, rounded(x * .5), y) || place(id, 0, y) ||
            place(id, x, rounded((y + move) * .5)))
          return;
      }
      if (place(id, 0, move) || place(id, 0, move + step) || place(id, 0, move - step) || place(id, -32, move) ||
          place(id, 32, move) || place(id, 0, 0))
        return;
      if (oneOf(g, om::lowerMarks) &&
          (place(id, 0, -96) || place(id, 0, -144) || place(id, -64, -80) || place(id, 64, -80)))
        return;
      if (g == om::damma)
        for (int y : {64, -64, 104, -104, 144})
          for (int x : {0, -44, 44})
            if (place(id, x, move + y)) return;
    }
    if (clear(i, g, 0, 0, pad)) return;
    int sign = item.output->y_offset >= 0 ? 1 : -1;
    for (int y : {32, 72, 112, 152})
      for (int x : {0, -40, 40, -80, 80})
        if (place(small, x, sign * y)) return;
    for (int x : {-48, 48, -72, 72, -96, 96})
      for (int y : {0, -20, 20, -40, 40})
        if (place(small, x, y)) return;
    if (g == om::kasratan || g == om::kasratanidgham)
      for (int y = -180; y >= -420; y -= 30)
        if (place(small, 0, y)) return;
  }

  std::pair<double, double> gaps(int i, const Placement& dots, const std::optional<Promotion>& promotion = {}) {
    double word = INFINITY, outside = INFINITY;
    auto& a = items[i];
    auto [l, b, r, t] = dots.box;
    for (int j : neighbours) {
      auto& other = items[j];
      if (other.line != a.line) continue;
      const auto& q = promotion && promotion->index == j ? promotion->pos : other.pos;
      if (max({q.box.l - r, l - q.box.r, q.box.b - t, b - q.box.t}) >= word * a.scale) continue;
      double d = inkGap(glyph(dots.id).ink, glyph(q.id).ink, rounded((q.x - dots.x) / a.scale),
                        rounded((q.y - dots.y) / a.scale));
      if (a.word == other.word)
        word = min(word, d);
      else
        outside = min(outside, d);
    }
    return {word, min(word, outside)};
  }

  std::optional<Promotion> recover(int i, const Placement& dots) {
    for (int k : vowels[items[i].word]) {
      const auto& a = items[k];
      int id = fullVowel(a.pos.id);
      if (!id) continue;
      for (int dy : {0, -32, 32}) {
        auto p = at(id, a.pos.x, a.pos.y + a.scale * dy, a.scale);
        if (!blocked(k, p, i, items[i].pos, 8)) continue;
        int n = a.line;
        int end = starts[min(n + 2, int(starts.size()) - 1)];
        int j = starts[max(0, n - 1)];
        for (; j < end; ++j)
          if (j != k && blocked(k, p, j, j == i ? dots : items[j].pos, 8)) break;
        if (j == end) return Promotion{k, dy, p};
      }
    }
    return {};
  }

  std::optional<Choice> propose(const DotPair& pair) {
    int i = pair.index;
    const auto& a = items[i];
    const auto& p = a.pos;
    bool tight = false, adjacent = false, stacked = false;
    gather(i);
    auto left = at(p.id, p.x - 28 * a.scale, p.y, a.scale);
    auto right = at(p.id, p.x + 28 * a.scale, p.y, a.scale);
    for (int j : neighbours) {
      const auto& q = items[j].pos;
      if (a.word != items[j].word || std::abs(q.box.l + q.box.r - p.box.l - p.box.r) <= 300 * a.scale) continue;
      bool close = blocked(i, left, j, q, 8);
      constexpr int dagger = om::smallalef_replacement;
      if (close && oneOf(q.id, {dagger, book(dagger), book(dagger) + 1})) return {};
      tight |= close || blocked(i, right, j, q, 8);
    }
    for (int k : {pair.previous, pair.next}) {
      if (k < 0) continue;
      const auto& q = items[pairs[k].index].pos;
      if (std::abs(q.x - p.x) <= 380 * a.scale && std::abs(q.y - p.y) <= 200 * a.scale) {
        adjacent = true;
        stacked |= q.id == om::stackedTa;
      }
    }
    bool small = !vowels[a.word].empty();
    if (!tight && (stacked || (!adjacent && !small))) return {};
    auto [original, closest] = gaps(i, p);
    std::optional<Choice> choice;
    auto tryDots = [&](int dx, int dy) {
      auto dots = clear(i, om::stackedTa, dx, dy, 8);
      if (!dots) return false;
      auto vowel = recover(i, *dots);
      auto [room, nearest] = gaps(i, *dots, vowel);
      if (room < original || nearest < closest) return false;
      double gain = room - original;
      if (!vowel) {
        if (!tight && !adjacent) return false;
        for (int x : {-32, 32})
          for (int y : {-32, 32})
            if (!clear(i, om::stackedTa, dx + x, dy + y, 8)) return false;
        if (adjacent && choice && gain <= choice->gain) return false;
      }
      choice = Choice{gain, dx, dy, *dots, vowel};
      return bool(vowel) || (!adjacent && !small);
    };
    for (int y : {0, 28, -28, 44, -44})
      if (tryDots(0, y)) return choice;
    if (adjacent)
      for (int x : {-48, 48})
        for (int y : {28, 44, 56, 68})
          if (tryDots(x, y)) return choice;
    return choice;
  }

  void apply(int i, const Choice& choice) {
    items[i].apply(choice.pos, choice.dx, choice.dy);
    if (auto v = choice.vowel) items[v->index].apply(v->pos, 0, v->dy);
  }

  void stackDots() {
    // In the preceding font this slot was the first redrawn letter.
    if (inventory.glyphs.size() <= om::stackedTa || inventory.glyphs[om::stackedTa].source != om::stackedTa) return;
    vowels.resize(protectedWords.size());
    for (int i = 0; i < items.size(); ++i)
      if (fullVowel(items[i].pos.id)) vowels[items[i].word].push_back(i);
    for (auto& pair : pairs) {
      if (!pair.eligible || items[pair.index].pos.id == om::stackedTa) continue;
      auto choice = propose(pair);
      if (!choice) continue;
      if (pair.next >= 0 && pairs[pair.next].eligible) {
        auto& next = pairs[pair.next];
        if (auto other = propose(next); other && other->gain > choice->gain) {
          apply(next.index, *other);
          choice = propose(pair);
        }
      }
      if (choice) apply(pair.index, *choice);
    }
  }

  void settleStop(int i) {
    auto& a = items[i];
    int g = a.pos.id;
    gather(i);
    // Walk down to the finished word without jumping over any intervening vowel.
    int room = 0;
    for (int d = 20; d <= 460; d += 20) {
      if (a.output->y_offset + glyph(g).box.b - d < 520 || !clear(i, g, 0, -d, 8)) break;
      room = d;
    }
    if (room > 100) a.apply(at(g, a.pos.x, a.pos.y + (100 - room) * a.scale, a.scale), 0, 100 - room);
  }

  // The searches above keep a mark near its letter. In the rare place where that
  // leaves it touching the next line, take the nearest spot clear of all ink.
  void release(int i) {
    auto& a = items[i];
    // Lines can differ in size, so compare the pixel runs in page units.
    auto touches = [&](const Placement& p, int pad) {
      double d = 4 * pad * a.scale;
      for (int j : neighbours) {
        const auto& b = items[j];
        if (b.pos.box.l > p.box.r + d || b.pos.box.r < p.box.l - d || b.pos.box.b > p.box.t + d ||
            b.pos.box.t < p.box.b - d)
          continue;
        for (auto s : glyph(p.id).ink)
          for (auto t : glyph(b.pos.id).ink)
            if (std::abs(p.y + 4 * s.y * a.scale - b.pos.y - 4 * t.y * b.scale) <= d + 2 * (a.scale + b.scale) &&
                p.x + 4 * s.left * a.scale <= b.pos.x + 4 * (t.right + 1) * b.scale + d &&
                p.x + 4 * (s.right + 1) * a.scale >= b.pos.x + 4 * t.left * b.scale - d)
              return true;
      }
      return false;
    };
    gather(i);
    if (!touches(a.pos, 0)) return;
    for (int pad : {5, 3, 2, 1}) {
      int best = INT_MAX, bx = 0, by = 0;
      for (int y = -360; y <= 360; y += 12)
        for (int x = -360; x <= 360; x += 12)
          if (x * x + y * y < best &&
              !touches(at(a.pos.id, a.pos.x + x * a.scale, a.pos.y + y * a.scale, a.scale), pad))
            best = x * x + y * y, bx = x, by = y;
      if (best == INT_MAX) continue;
      a.apply(at(a.pos.id, a.pos.x + bx * a.scale, a.pos.y + by * a.scale, a.scale), bx, by);
      return;
    }
  }

  void lower(int i) {
    auto& a = items[i];
    auto& b = items[i + 1];
    if (b.pos.y < a.pos.y || std::abs(a.pos.x - b.pos.x) > 350 * a.scale) return;
    gather(i, 2);
    for (int d = 96; d >= 8; d -= 8) {
      if (a.pos.box.b - d * a.scale < 460 * a.scale - 1800 * a.line) continue;
      auto lo = clear(i, a.pos.id, 0, -d, 5);
      if (!lo) continue;
      if (auto hi = clear(i + 1, b.pos.id, 0, -d, 5)) {
        a.apply(*lo, 0, -d);
        b.apply(*hi, 0, -d);
        return;
      }
    }
  }

  bool distinct(Box a, double s) {
    for (int j : neighbours) {
      auto& p = items[j].pos;
      if (!slash(p.id)) continue;
      auto b = p.box;
      if ((std::abs(a.r - b.l) < 110 * s && std::abs(a.t - b.b) < 135 * s) ||
          (std::abs(a.l - b.r) < 110 * s && std::abs(a.b - b.t) < 135 * s))
        return false;
    }
    return true;
  }

  void lengthen(int i, double span) {
    auto& a = items[i];
    if (protectedWords[a.word]) return;
    gather(i, 1, 650);
    double s = a.scale;
    auto [l, b, r, t] = a.pos.box;
    for (int mark : om::lengths) {
      int id = book(mark);
      auto box = glyph(id).box;
      double width = box.r - box.l;
      if (width > span + 28) continue;
      double gain = width - (r - l) / s;
      if (gain < 48) return;
      int dx = rounded(((l + r - 2 * a.pos.x) / s - box.l - box.r) / 2);
      int dy = rounded(((b + t - 2 * a.pos.y) / s - box.b - box.t) / 2);
      for (int down : {min(145, rounded(gain * .36)), 0}) {
        auto p = clear(i, id, dx, dy - down, 8);
        if (p && distinct(p->box, s)) {
          a.apply(*p, dx, dy - down);
          return;
        }
      }
    }
  }
};

}  // namespace

void fitOldMadinahMarks(vector<LineLayoutInfo>& page, hb_font_t* font) {
  auto* face = hb_font_get_face(font);
  if (hb_face_get_glyph_count(face) <= om::lastSign) return;
  static hb_user_data_key_t key;
  auto* inventory = static_cast<Inventory*>(hb_face_get_user_data(face, &key));
  if (!inventory) {
    auto data = std::make_unique<Inventory>(face);
    if (hb_face_set_user_data(face, &key, data.get(), [](void* p) { delete static_cast<Inventory*>(p); }, false))
      inventory = data.release();
    else
      inventory = static_cast<Inventory*>(hb_face_get_user_data(face, &key));
  }
  Fitter fitter{font, *inventory};
  for (int n = 0; n < page.size(); ++n) fitter.collect(page[n], n);
  fitter.starts.push_back(fitter.items.size());
  std::sort(fitter.jobs.begin(), fitter.jobs.end(),
            [](auto& a, auto& b) { return a.priority == b.priority ? a.index > b.index : a.priority > b.priority; });
  for (auto job : fitter.jobs) fitter.fit(job);
  for (int i : fitter.stacks) fitter.lower(i);
  for (auto [i, span] : fitter.strokes) fitter.lengthen(i, span);
  for (int i = 0; i < fitter.items.size(); ++i)
    if (stop(fitter.items[i].pos.id)) fitter.settleStop(i);
  fitter.stackDots();
  for (auto& job : fitter.jobs) fitter.release(job.index);
}

}  // namespace digitalkhatt::justify
