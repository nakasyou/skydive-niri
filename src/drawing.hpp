#pragma once
#include "json.hpp"
struct TooManyCanvases : std::runtime_error {
  TooManyCanvases() : std::runtime_error("too_many_canvases") {}
};
struct CanvasInfo {
  string id;
  bool open;
};
using CanvasList = std::vector<CanvasInfo>;
struct Drawings {
  int w, h;
  Array shapes, panels, clip, polygon;
  Json selecting, bg;
  std::map<std::pair<string, string>, Json> cursors;
  std::deque<string> closed;
  Object scene() const;
  CanvasList canvases() const;
  void edit(string type, const Object &cmd);
  void ink(const Object &, Json target, Json id);
  // Returns no frame once the final scene is due.
  std::optional<Object> animationFrame(const Drawings &old, double speed, double elapsed) const;
};
inline Object xy(double x, double y) {
  return {{"x", x}, {"y", y}};
}
