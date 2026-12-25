#include "drawing.hpp"
#include <regex>
static double coord(const Json &v, double lo = -65536, double hi = 65536) {
  return number(v, lo, hi);
}
static double x(const Json &v) {
  return coord(v.at("x"));
}
static double y(const Json &v) {
  return coord(v.at("y"));
}
static Object point(const Json &p) {
  if (!p.is_array())
    return xy(x(p), y(p));
  check(p.as_array().size() == 2);
  return xy(coord(p.at(0)), coord(p.at(1)));
}
static Array path(const Array &input, size_t min = 1, Json prev = nullptr) {
  static const std::regex pair(R"(^([+-]?(?:\d+\.?\d*|\.\d+)),([+-]?(?:\d+\.?\d*|\.\d+))$)");
  check(input.size() >= min && input.size() <= 8192);
  Array out;
  for (auto &v : input) {
    if (!v.is_string())
      prev = point(v);
    else {
      string s = str(v);
      std::smatch m;
      check(std::regex_match(s, m, pair));
      auto axis = [&](string n, const char *name) {
        return coord(g_ascii_strtod(n.c_str(), nullptr) +
                     ((n[0] == '+' || n[0] == '-') ? coord(prev.at(name)) : 0));
      };
      prev = xy(axis(m[1], "x"), axis(m[2], "y"));
    }
    out.push_back(prev);
  }
  return out;
}
static string label(const Json &v) {
  string s = str(v);
  check(!s.empty() && s.size() <= 8192 && s.find('\0') == string::npos);
  return s;
}
static string color(Json value) {
  static const Object palette = {
      {"red", "#ff453a"},     {"blue", "#0a84ff"},    {"green", "#30d158"},         {"pink", "#ff375f"},
      {"orange", "#ff9f0a"},  {"yellow", "#ffd60a"},  {"purple", "#bf5af2"},        {"black", "#000000"},
      {"white", "#ffffff"},   {"gray", "#8e8e93"},    {"grey", "#8e8e93"},          {"cyan", "#64d2ff"},
      {"teal", "#40c8e0"},    {"clear", "#00000000"}, {"transparent", "#00000000"}, {"none", "#00000000"},
      {"system", "#101522da"}};
  auto s = str(value);
  std::ranges::transform(s, s.begin(), g_ascii_tolower);
  if (palette.contains(s))
    return field(palette, s);
  if (s.starts_with("#"))
    s.erase(0, 1);
  check(s.find_first_not_of("0123456789abcdef") == s.npos);
  if (s.size() == 3 || s.size() == 4) {
    string r = "#";
    for (char c : s) {
      r += c;
      r += c;
    }
    return r;
  }
  check(s.size() == 6 || s.size() == 8);
  return "#" + s;
}
static Object shape(string t, const Object &c) {
  static const Object sizes = {{"large_title", 34}, {"largeTitle", 34}, {"title1", 28},   {"title2", 22},
                               {"title3", 20},      {"headline", 17},   {"body", 17},     {"callout", 16},
                               {"subheadline", 15}, {"footnote", 13},   {"caption1", 12}, {"caption2", 11}};
  auto style = fallback(get(c, "style"), Object{}).as_object();
  auto v = [&](string k, Json def = nullptr) { return fallback(get(c, k), def); };
  bool platter = t == "platter", text = platter && v("size").is_null() && v("to").is_null();
  string base = color(fallback(get(style, "color"), v("color", platter ? "white" : "red")));
  string fill = color(fallback(get(style, "fill"), t == "fill" ? Json(base)
                                                   : platter   ? fallback(get(style, "color"), "#151827dc")
                                                               : Json("none")));
  auto stroke = text ? v("color", fill.starts_with("#ffffff") ? "black" : "white")
                     : Json(t == "fill" ? "none" : base);
  Object s{{"kind", t},
           {"width", coord(fallback(get(style, "width"), 3), .01, 256)},
           {"stroke", color(fallback(get(style, "stroke"), stroke))},
           {"fill", fill}};
  Array pts;
  if (t == "label" || text) {
    pts.emplace_back(point(v("at", v("origin", c))));
    s["text"] = label(v("text", v("title")));
    s["size"] = fallback(get(sizes, field(style, "text_style")), 17);
  } else if (t == "line")
    pts = Array{point(v("from")), point(v("to"))};
  else if (t == "polyline")
    pts = path(c.at("points").as_array(), 2);
  else if (t == "arc" || t == "circle") {
    pts.emplace_back(point(v("center", v("at"))));
    s["radius"] = coord(v("radius"), .01);
    s["start"] = t == "arc" ? coord(v("start_degrees")) : 0;
    s["end"] = t == "arc" ? coord(v("end_degrees")) : 360;
  } else {
    Json a = point(v("origin", v("from", v("at", c)))), b = v("to");
    if (b.is_null()) {
      auto size = v("size");
      if (size.is_array())
        size = point(size);
      b = xy(x(a) + coord(fallback(get(size, "x"), get(size, "width")), 1),
             y(a) + coord(fallback(get(size, "y"), get(size, "height")), 1));
    } else {
      b = point(b);
      check(x(b) > x(a) && y(b) > y(a));
    }
    pts = Array{a, b};
    if (platter)
      s["radius"] = coord(v("radius", 12), 0);
  }
  if (one(t, {"line", "polyline"}))
    check(std::ranges::any_of(pts, [&](auto &p) { return p != pts.front(); }));
  s["points"] = std::move(pts);
  return s;
}
static void targetShape(Object &s, const Json &target, const Json &id) {
  if (!target.is_null())
    s["canvas"] = target;
  else
    s.erase("canvas");
  if (!id.is_null())
    s["id"] = id;
  else
    s.erase("id");
}
void Drawings::ink(const Object &c, Json target, Json id) {
  string tool = field(c, "tool", get(c, "text").is_null() ? "pen" : "text1"),
         g = field(c, "gesture", "stroke");
  auto here = [&](const Json &s) { return get(s, "canvas") == target; };
  auto cursor = std::pair{str(target), tool};
  Json prev = cursors[cursor];
  auto &a = get(c, "points");
  auto &at = get(c, "at");
  auto &size = get(c, "size");
  auto &col = get(c, "color");
  auto &speed = get(c, "speed");
  if (!speed.is_null())
    coord(speed, 1, 10000);
  if (tool == "bg") {
    auto &incoming = a.as_array();
    check(incoming.size() <= 2048 && std::ranges::all_of(incoming, [](auto &p) { return p.is_string(); }) &&
          at.is_null() && get(c, "text").is_null() && (g == "move" || incoming.empty()));
    if (g == "on" || g == "off") {
      check(size.is_null() && speed.is_null() && (g == "on" || col.is_null()));
      bg = g == "on" ? Json(color(fallback(col, "system"))) : Json();
      return;
    }
    check(polygon.empty());
    auto it = std::ranges::find_if(shapes, [&](auto &s) { return here(s) && get(s, "ink") == "bg"; });
    if (g == "down") {
      check(!prev.is_null() && it == shapes.end());
      if (!id.is_null())
        remove_if(shapes, [&](auto &s) { return here(s) && get(s, "id") == id; });
      double width = coord(fallback(size, 4), .1, 256);
      Object mark{{"kind", "polyline"},   {"ink", "bg"},   {"points", Array{prev}},
                  {"width", width},       {"size", width}, {"stroke", color(fallback(col, "white"))},
                  {"fill", color("none")}};
      targetShape(mark, target, id);
      shapes.emplace_back(mark);
      return;
    }
    check(col.is_null() && size.is_null());
    if (g == "lift") {
      check(it != shapes.end() && speed.is_null());
      it->as_object().erase("ink");
      return;
    }
    check(g == "move");
    auto points = path(incoming, 1, prev);
    cursors[cursor] = points.back();
    if (it != shapes.end()) {
      auto &p = it->at("points").as_array();
      check(p.size() + points.size() <= 8192);
      append(p, points);
    }
    return;
  }
  if (tool == "selection" && one(g, {"copy", "cut", "paste"})) {
    check(polygon.empty());
    if (g != "paste") {
      clip.clear();
      remove_if(shapes, [&](auto &s) {
        if (!here(s) || get(s, "selected") != true)
          return false;
        clip.push_back(s);
        return g == "cut";
      });
      check(!clip.empty());
      return;
    }
    check(!clip.empty());
    auto &o = clip.front().at("points").at(0);
    auto dest = a.is_array() && !a.as_array().empty() ? path(a.as_array(), 1, prev).front()
                                                      : Json(xy(x(o) + 12, y(o) + 12));
    for (auto &s : shapes)
      s.as_object()["selected"] = false;
    for (auto s : clip) {
      targetShape(s.as_object(), target, nullptr);
      s.as_object().erase("ink");
      for (auto &p : s.at("points").as_array())
        p = xy(x(p) + x(dest) - x(o), y(p) + y(dest) - y(o));
      shapes.push_back(std::move(s));
    }
    return;
  }
  check(one(g, {"stroke", "hold", "lift"}));
  auto pts = path(a.is_null() ? (at.is_null() ? Array{} : Array{at}) : a.as_array(), 0, prev);
  if (!pts.empty())
    cursors[cursor] = pts.back();
  if (tool == "selection") {
    check(size.is_null() && col.is_null() && speed.is_null());
    check(polygon.empty() ? g != "lift" : selecting == target && g != "stroke");
    append(polygon, pts);
    check(!polygon.empty() && polygon.size() <= 8192);
    selecting = target;
    if (g == "hold")
      return;
    double l = 65536, r = -65536, t = l, b = r;
    for (auto &p : polygon) {
      l = std::min(l, x(p));
      r = std::max(r, x(p));
      t = std::min(t, y(p));
      b = std::max(b, y(p));
    }
    auto inside = [&](auto &p) {
      if (x(p) < l || x(p) > r || y(p) < t || y(p) > b)
        return false;
      if (polygon.size() < 3)
        return true;
      bool found = false;
      auto last = &polygon.back();
      for (auto &q : polygon) {
        if ((y(q) > y(p)) != (y(*last) > y(p)) &&
            x(p) < (x(*last) - x(q)) * (y(p) - y(q)) / (y(*last) - y(q)) + x(q))
          found = !found;
        last = &q;
      }
      return found;
    };
    for (auto &s : shapes)
      s.as_object()["selected"] = here(s) && std::ranges::any_of(s.at("points").as_array(), inside);
    polygon.clear();
    return;
  }
  check(polygon.empty());
  static const Object pens = {{"pen", "red"},     {"pen2", "blue"},   {"pen3", "green"}, {"pen4", "yellow"},
                              {"pen5", "purple"}, {"pen6", "orange"}, {"pen7", "pink"}};
  bool text = tool == "text1", erase = tool == "eraser";
  check(text || erase || pens.contains(tool));
  if (text && pts.empty())
    pts.push_back(fallback(prev, xy(w / 5., h / 5.)));
  bool active = !shapes.empty() && here(shapes.back()) && field(shapes.back(), "ink") == tool;
  if (g == "lift" || (g == "hold" && active)) {
    check(active);
    auto &s = shapes.back().as_object();
    auto &p = s.at("points").as_array();
    append(p, pts);
    check(p.size() <= 8192);
    if (g == "lift")
      s.erase("ink");
    return;
  }
  check(!pts.empty() && (!text || pts.size() == 1));
  auto width = coord(fallback(size, text ? 20 : erase ? 24 : 4), .1, 256);
  Object s{{"kind", text    ? "label"
                    : erase ? "eraser"
                            : "polyline"},
           {"points", pts},
           {"size", width},
           {"width", width},
           {"stroke", color(fallback(col, Json(field(pens, tool, "white"))))},
           {"fill", text && !bg.is_null() ? bg : Json(color("none"))}};
  if (text)
    s["text"] = label(c.at("text"));
  if (g == "hold")
    s["ink"] = tool;
  targetShape(s, target, id);
  shapes.emplace_back(s);
}
Object Drawings::scene() const {
  Object data{{"width", w}, {"height", h}, {"shapes", shapes}, {"canvases", panels}};
  auto &marks = data.at("shapes").as_array();
  if (!polygon.empty()) {
    Object s{{"kind", "polyline"},
             {"points", polygon},
             {"width", 2},
             {"stroke", "#64d2ff"},
             {"fill", "#64d2ff20"}};
    targetShape(s, selecting, nullptr);
    marks.emplace_back(s);
  }
  check(marks.size() <= 1024);
  wireBytes(data, 1 << 20);
  return data;
}
CanvasList Drawings::canvases() const {
  if (panels.size() + closed.size() > 32)
    throw TooManyCanvases();
  CanvasList out;
  for (auto &p : panels)
    out.push_back({field(p, "id"), true});
  for (auto &k : closed)
    out.push_back({k, false});
  return out;
}
void Drawings::edit(string t, const Object &c) {
  auto name = [](const Json &n) {
    return n.is_null()     ? Json()
           : n.is_number() ? Json(std::to_string(integer(n, -9007199254740991LL)))
                           : Json(ident(n));
  };
  auto target = name(get(c, "canvas_id")), id = name(get(c, "drawing_id"));
  if (t == "annotations.clear") {
    for (auto &p : panels)
      closed.push_back(field(p, "id"));
    while (closed.size() > 32)
      closed.pop_front();
    panels.clear();
    shapes.clear();
    clip.clear();
    polygon.clear();
    cursors.clear();
    bg = nullptr;
    return;
  }
  auto panel = [&](auto &p) { return get(p, "id") == target; };
  if (t == "canvas") {
    auto n = ident(c.at("canvas_id"));
    for (auto p = n.data(); *p; p = g_utf8_next_char(p)) {
      auto ch = g_utf8_get_char(p);
      // Unicode White_Space also includes vertical tab and NEXT LINE.
      check(!g_unichar_isspace(ch) && ch != '\v' && ch != 0x85);
    }
    auto pair = [](const Json &p) {
      for (auto &v : p.as_array())
        integer(v, -65536);
      return Json(point(p));
    };
    auto a = pair(c.at("origin")), size = pair(c.at("size"));
    check(x(size) >= 1 && y(size) >= 1);
    remove_if(panels, panel);
    std::erase(closed, n);
    panels.emplace_back(Object{{"id", target},
                               {"title", label(fallback(get(c, "title"), "Canvas"))},
                               {"x", x(a)},
                               {"y", y(a)},
                               {"width", x(size)},
                               {"height", y(size)}});
    return;
  }
  auto it = std::ranges::find_if(panels, panel);
  check(target.is_null() || it != panels.end());
  if (!id.is_null() &&
      !(t == "ink" && (get(c, "tool") == "bg" || one(field(c, "gesture"), {"hold", "lift"}))))
    remove_if(shapes, [&](auto &s) { return get(s, "canvas") == target && get(s, "id") == id; });
  if (t == "ink")
    ink(c, target, id);
  else {
    auto s = shape(t, c);
    targetShape(s, target, id);
    double width = target.is_null() ? w : number(it->at("width")),
           height = target.is_null() ? h : number(it->at("height"));
    for (auto &p : s.at("points").as_array())
      check(x(p) >= 0 && x(p) <= width && y(p) >= 0 && y(p) <= height);
    if (t == "circle" || t == "arc")
      check(number(s.at("radius")) <= std::max(width, height));
    shapes.emplace_back(s);
  }
  return;
}
std::optional<Object> Drawings::animationFrame(const Drawings &old, double speed, double elapsed) const {
  size_t i = shapes.size();
  while (i && i <= old.shapes.size() && old.shapes[i - 1] == shapes[i - 1])
    --i;
  if (!i)
    return {};
  --i;
  auto &mark = shapes[i];
  auto points = mark.at("points").as_array();
  if (points.size() < 2 || mark.as_object().contains("text"))
    return {};
  size_t start = 0;
  if (i < old.shapes.size() && !get(old.shapes[i], "ink").is_null()) {
    auto &prev = old.shapes[i].at("points").as_array();
    if (prev.size() <= points.size() && prev.front() == points.front())
      start = prev.size() - 1;
  }
  std::vector<double> lengths{0};
  for (size_t j = start + 1; j < points.size(); j++)
    lengths.push_back(lengths.back() +
                      hypot(x(points[j]) - x(points[j - 1]), y(points[j]) - y(points[j - 1])));
  auto duration = std::min(5000., lengths.back() * 1000 / speed);
  if (elapsed >= duration)
    return {};
  double dist = lengths.back() * elapsed / duration;
  size_t j = std::upper_bound(lengths.begin(), lengths.end(), dist) - lengths.begin();
  if (j == lengths.size())
    return {};
  double f = (dist - lengths[j - 1]) / (lengths[j] - lengths[j - 1]);
  auto &a = points[start + j - 1];
  auto &b = points[start + j];
  Array partial(points.begin(), points.begin() + start + j);
  partial.emplace_back(xy(std::lerp(x(a), x(b), f), std::lerp(y(a), y(b), f)));
  auto partialScene = *this;
  partialScene.shapes[i].at("points") = std::move(partial);
  return partialScene.scene();
}
