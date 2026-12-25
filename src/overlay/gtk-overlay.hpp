#pragma once
#include "json.hpp"
#include <expected>
#include <future>
#include <variant>

namespace ui {
// GTK owns the process default GLib context. Session I/O runs in its own context.
int run(std::function<int()> session);

struct Geometry {
    int width, height, x, y;
    uint32_t seat;
    bool x11;
    bool demo = false;
};
using Event = std::variant<string, bool>; // Submitted text or requested microphone state.
enum class ReviewOutcome { Continued, Elapsed };
struct ReviewCancelled {};
using ReviewResponse = std::expected<ReviewOutcome, ReviewCancelled>;
inline constexpr auto cancelledReview = std::unexpected(ReviewCancelled{});
struct Channel;
class GtkControls {
  public:
    GtkControls();
    ~GtkControls();
    GtkControls(const GtkControls &) = delete;
    GtkControls &operator=(const GtkControls &) = delete;
    std::future<bool> open(Geometry geometry);
    bool poll(std::deque<Event> &events);
    void task(string title);
    void microphone(bool on);
    void pointer(int x, int y, bool click);
    void angle(double degrees);
    std::future<bool> render(Object scene);
    std::future<ReviewResponse> confirm(int x, int y, int ms, string action);
    void cancel();

  private:
    std::shared_ptr<Channel> channel;
};
} // namespace ui
