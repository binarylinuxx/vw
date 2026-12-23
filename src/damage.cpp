#include "damage.hpp"

#include <algorithm>

namespace vw {
namespace {

constexpr std::size_t most_boxes = 8;

bool near(const Box& a, const Box& b) {
  return a.x0 < b.x1 + damage_gap && b.x0 < a.x1 + damage_gap && a.y0 < b.y1 + damage_gap &&
         b.y0 < a.y1 + damage_gap;
}

Box joined(const Box& a, const Box& b) {
  return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)};
}

void insert(std::vector<Box>& boxes, Box box) {
  if (box.empty()) return;
  for (std::size_t index = 0; index < boxes.size();) {
    if (!near(boxes[index], box)) {
      ++index;
      continue;
    }
    box = joined(boxes[index], box);
    boxes.erase(boxes.begin() + static_cast<std::ptrdiff_t>(index));
    index = 0;
  }
  boxes.push_back(box);
  if (boxes.size() <= most_boxes) return;
  for (const Box& other : boxes) box = joined(box, other);
  boxes.assign(1, box);
}

}  // namespace

std::vector<Box> changed_boxes(const Contents& before, const Contents& after) {
  if (before.width != after.width || before.height != after.height) return {after.bounds()};
  std::vector<Box> boxes;
  const auto& a = before.items;
  const auto& b = after.items;
  const auto same = [](const Contents::Item& x, const Contents::Item& y) {
    return x.digest == y.digest && x.box == y.box;
  };
  if (a.size() == b.size()) {
    for (std::size_t index = 0; index < a.size(); ++index) {
      if (same(a[index], b[index])) continue;
      insert(boxes, a[index].box);
      insert(boxes, b[index].box);
    }
  } else {
    const std::size_t shortest = std::min(a.size(), b.size());
    std::size_t head = 0;
    while (head < shortest && same(a[head], b[head])) ++head;
    std::size_t tail = 0;
    while (tail < shortest - head && same(a[a.size() - 1 - tail], b[b.size() - 1 - tail])) ++tail;
    for (std::size_t index = head; index < a.size() - tail; ++index) insert(boxes, a[index].box);
    for (std::size_t index = head; index < b.size() - tail; ++index) insert(boxes, b[index].box);
  }
  if (!boxes.empty() && (before.backdrop || after.backdrop)) return {after.bounds()};
  return boxes;
}

}  // namespace vw
