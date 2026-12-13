#include "sprite_gen.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <utility>
#include <vector>

// A port of Ghostty's sprite face (src/font/sprite) including the parts of z2d
// it rasterizes with: 4x4 multisampled non-zero fills, src-over compositing on
// an alpha surface, cairo-style curve flattening, arcs, pens and path offsets.

namespace ghostty_android {
namespace {

constexpr double kPi = std::numbers::pi;
constexpr double kTolerance = 0.1;
constexpr double kMiterLimit = 10.0;

constexpr uint8_t kOn = 0xFF;
constexpr uint8_t kOff = 0x00;
constexpr uint8_t kShadeLight = 0x40;
constexpr uint8_t kShadeMedium = 0x80;
constexpr uint8_t kShadeDark = 0xC0;

int sat(int a, int b) { return a > b ? a - b : 0; }

// ---------------------------------------------------------------------------
// Geometry

struct Point {
  double x;
  double y;
  bool operator==(const Point&) const = default;
};

int signOf(double v) { return (v > 0) - (v < 0); }

struct Slope {
  double dx;
  double dy;

  static Slope between(Point a, Point b) { return {b.x - a.x, b.y - a.y}; }

  Slope normalized() const {
    if (dx == 0.0) return {0.0, dy > 0.0 ? 1.0 : -1.0};
    if (dy == 0.0) return {dx > 0.0 ? 1.0 : -1.0, 0.0};
    const double mag = std::hypot(dx, dy);
    return {dx / mag, dy / mag};
  }

  int compare(Slope b) const {
    constexpr double eps = std::numeric_limits<double>::epsilon();
    const double bdy = std::abs(b.dy - dy) > eps ? b.dy : dy;
    const double bdx = std::abs(b.dx - dx) > eps ? b.dx : dx;
    const int cmp = signOf(dy * bdx - bdy * dx);
    if (cmp != 0) return cmp;
    if (dx == 0 && dy == 0 && bdx == 0 && bdy == 0) return 0;
    if (dx == 0 && dy == 0) return 1;
    if (bdx == 0 && bdy == 0) return -1;
    if (signOf(dx) != signOf(bdx) || signOf(dy) != signOf(bdy)) {
      return (dx > 0 || (dx == 0 && dy > 0)) ? -1 : 1;
    }
    return 0;
  }

  // Without the tie breakers of compare(): opposite slopes compare equal.
  int compareLinear(Slope b) const {
    constexpr double eps = std::numeric_limits<double>::epsilon();
    const double bdy = std::abs(b.dy - dy) > eps ? b.dy : dy;
    const double bdx = std::abs(b.dx - dx) > eps ? b.dx : dx;
    return signOf(dy * bdx - bdy * dx);
  }
};

bool miterWithinLimit(Slope in, Slope out) {
  const double dot = in.dx * out.dx + in.dy * out.dy;
  return 2 <= kMiterLimit * kMiterLimit * (1 + dot);
}

// One stroked segment p0 -> p1; cw/ccw are the stroke edges offset by half the
// width to either side.
struct Face {
  Point p0;
  Point p1;
  Slope slope;
  Point p0cw;
  Point p0ccw;
  Point p1cw;
  Point p1ccw;

  Face(Point a, Point b, double halfWidth) : p0(a), p1(b), slope(Slope::between(a, b).normalized()) {
    const double ox = -slope.dy * halfWidth;
    const double oy = slope.dx * halfWidth;
    p0cw = {a.x + ox, a.y + oy};
    p0ccw = {a.x - ox, a.y - oy};
    p1cw = {b.x + ox, b.y + oy};
    p1ccw = {b.x - ox, b.y - oy};
  }
};

Point miterPoint(const Face& in, const Face& out, bool clockwise) {
  const Point ip = clockwise ? in.p1ccw : in.p1cw;
  const Point op = clockwise ? out.p0ccw : out.p0cw;
  const Slope is = in.slope;
  const Slope os = out.slope;
  const double y = ((op.x - ip.x) * is.dy * os.dy - op.y * os.dx * is.dy + ip.y * is.dx * os.dy) /
                   (is.dx * os.dy - os.dx * is.dy);
  const double x = std::abs(is.dy) >= std::abs(os.dy) ? (y - ip.y) * is.dx / is.dy + ip.x
                                                      : (y - op.y) * os.dx / os.dy + op.x;
  return {x, y};
}

struct PenVertex {
  Point point;
  Slope cw;
  Slope ccw;
};

std::vector<PenVertex> makePen(double thickness) {
  const double radius = thickness / 2;
  int count;
  if (kTolerance >= radius * 4) {
    count = 1;
  } else if (kTolerance >= radius) {
    count = 4;
  } else {
    const double delta = std::acos(1 - kTolerance / radius);
    if (delta == 0) {
      count = 4;
    } else {
      count = static_cast<int>(std::ceil(2 * kPi / delta));
      if (count < 4) {
        count = 4;
      } else if (count % 2 != 0) {
        count += 1;
      }
    }
  }
  std::vector<PenVertex> pen(count);
  for (int i = 0; i < count; ++i) {
    const double theta = 2 * kPi * i / count;
    pen[i].point = {radius * std::cos(theta), radius * std::sin(theta)};
  }
  for (int i = 0; i < count; ++i) {
    const int next = i == count - 1 ? 0 : i + 1;
    const int prev = i == 0 ? count - 1 : i - 1;
    pen[i].cw = Slope::between(pen[prev].point, pen[i].point);
    pen[i].ccw = Slope::between(pen[i].point, pen[next].point);
  }
  return pen;
}

// Pen vertices on the outside of a turn from `from` to `to`, in plot order.
template <class F>
void forEachPenVertex(const std::vector<PenVertex>& pen, Slope from, Slope to, bool clockwise, F&& f) {
  const int len = static_cast<int>(pen.size());
  int start;
  int end;
  if (clockwise) {
    int low = 0;
    int high = len;
    int i = (low + high) >> 1;
    while (high - low > 1) {
      if (pen[i].cw.compare(from) < 0) {
        low = i;
      } else {
        high = i;
      }
      i = (low + high) >> 1;
    }
    if (pen[i].cw.compare(from) < 0) {
      i += 1;
      if (i == len) i = 0;
    }
    start = i;
    if (to.compare(pen[i].ccw) >= 0) {
      low = i;
      high = i + len;
      i = (low + high) >> 1;
      while (high - low > 1) {
        const int j = i >= len ? i - len : i;
        if (pen[j].cw.compare(to) > 0) {
          high = i;
        } else {
          low = i;
        }
        i = (low + high) >> 1;
      }
      if (i >= len) i -= len;
    }
    end = i;
  } else {
    int low = 0;
    int high = len;
    int i = (low + high) >> 1;
    while (high - low > 1) {
      if (from.compare(pen[i].ccw) < 0) {
        low = i;
      } else {
        high = i;
      }
      i = (low + high) >> 1;
    }
    if (from.compare(pen[i].ccw) < 0) {
      i += 1;
      if (i == len) i = 0;
    }
    start = i;
    if (pen[i].cw.compare(to) <= 0) {
      low = i;
      high = i + len;
      i = (low + high) >> 1;
      while (high - low > 1) {
        const int j = i >= len ? i - len : i;
        if (to.compare(pen[j].ccw) > 0) {
          high = i;
        } else {
          low = i;
        }
        i = (low + high) >> 1;
      }
      if (i >= len) i -= len;
    }
    end = i;
  }
  for (int idx = start; idx != end;) {
    f(pen[idx].point);
    if (clockwise) {
      if (++idx == len) idx = 0;
    } else {
      if (idx == 0) idx = len;
      --idx;
    }
  }
}

// ---------------------------------------------------------------------------
// Curves

struct Knots {
  Point a;
  Point b;
  Point c;
  Point d;

  double errorSq() const {
    double bdx = b.x - a.x;
    double bdy = b.y - a.y;
    double cdx = c.x - a.x;
    double cdy = c.y - a.y;
    if (a.x != d.x || a.y != d.y) {
      const double ddx = d.x - a.x;
      const double ddy = d.y - a.y;
      const double dd = ddx * ddx + ddy * ddy;
      const double bd = bdx * ddx + bdy * ddy;
      if (bd >= dd) {
        bdx -= ddx;
        bdy -= ddy;
      } else {
        bdx -= bd / dd * ddx;
        bdy -= bd / dd * ddy;
      }
      const double cd = cdx * ddx + cdy * ddy;
      if (cd >= dd) {
        cdx -= ddx;
        cdy -= ddy;
      } else {
        cdx -= cd / dd * ddx;
        cdy -= cd / dd * ddy;
      }
    }
    return std::max(bdx * bdx + bdy * bdy, cdx * cdx + cdy * cdy);
  }

  // Keeps the first half, returns the second.
  Knots split() {
    const auto mid = [](Point p, Point q) { return Point{p.x + (q.x - p.x) / 2, p.y + (q.y - p.y) / 2}; };
    const Point ab = mid(a, b);
    const Point bc = mid(b, c);
    const Point cd = mid(c, d);
    const Point abbc = mid(ab, bc);
    const Point bccd = mid(bc, cd);
    const Point center = mid(abbc, bccd);
    const Knots second{center, bccd, cd, d};
    b = ab;
    c = abbc;
    d = center;
    return second;
  }
};

template <class F>
void decomposeInto(Knots& s1, Point start, double toleranceSq, F& lineTo) {
  if (s1.errorSq() < toleranceSq) {
    if (!(s1.a == start)) lineTo(s1.a);
    return;
  }
  Knots s2 = s1.split();
  decomposeInto(s1, start, toleranceSq, lineTo);
  decomposeInto(s2, start, toleranceSq, lineTo);
}

template <class F>
void flattenCurve(Point a, Point b, Point c, Point d, F&& lineTo) {
  if (a == b && c == d) {
    lineTo(d);
    return;
  }
  Knots knots{a, b, c, d};
  decomposeInto(knots, a, kTolerance * kTolerance, lineTo);
  lineTo(d);
}

double arcMaxAngle(double tolerance) {
  struct Entry {
    double angle;
    double err;
  };
  static constexpr Entry kTable[] = {
      {kPi / 1.0, 0.0185185185185185036127},  {kPi / 2.0, 0.000272567143730179811158},
      {kPi / 3.0, 2.38647043651461047433e-05}, {kPi / 4.0, 4.2455377443222443279e-06},
      {kPi / 5.0, 1.11281001494389081528e-06}, {kPi / 6.0, 3.72662000942734705475e-07},
      {kPi / 7.0, 1.47783685574284411325e-07}, {kPi / 8.0, 6.63240432022601149057e-08},
      {kPi / 9.0, 3.2715520137536980553e-08},  {kPi / 10.0, 1.73863223499021216974e-08},
      {kPi / 11.0, 9.81410988043554039085e-09},
  };
  for (const Entry& e : kTable) {
    if (e.err < tolerance) return e.angle;
  }
  double angle = 0;
  for (int i = std::size(kTable); i < 1000; ++i) {
    angle = kPi / i;
    const double err = 2.0 / 27.0 * std::pow(std::sin(angle / 4), 6) / std::pow(std::cos(angle / 4), 2);
    if (err <= tolerance) break;
  }
  return angle;
}

// ---------------------------------------------------------------------------
// Paths

enum class NodeKind : uint8_t { MoveTo, LineTo, CurveTo, Close };

// MoveTo and LineTo use p1.
struct PathNode {
  NodeKind kind;
  Point p1{};
  Point p2{};
  Point p3{};
};

using Nodes = std::vector<PathNode>;

// Builds nodes in canvas coordinates from cell coordinates.
class Path {
 public:
  explicit Path(Point origin) : origin_(origin) {}

  const Nodes& nodes() const { return nodes_; }

  void moveTo(double x, double y) {
    const Point p = map(x, y);
    if (!nodes_.empty() && nodes_.back().kind == NodeKind::MoveTo && nodes_.back().p1 == p) return;
    nodes_.push_back({NodeKind::MoveTo, p});
    initial_ = p;
    current_ = p;
    hasCurrent_ = true;
  }

  void lineTo(double x, double y) {
    if (!hasCurrent_) {
      moveTo(x, y);
      return;
    }
    const Point p = map(x, y);
    nodes_.push_back({NodeKind::LineTo, p});
    current_ = p;
  }

  void curveTo(double x1, double y1, double x2, double y2, double x3, double y3) {
    if (!hasCurrent_) return;
    const Point p3 = map(x3, y3);
    nodes_.push_back({NodeKind::CurveTo, map(x1, y1), map(x2, y2), p3});
    current_ = p3;
  }

  void close() {
    if (!hasCurrent_) return;
    nodes_.push_back({NodeKind::Close});
    nodes_.push_back({NodeKind::MoveTo, initial_});
    current_ = initial_;
  }

  void arc(double xc, double yc, double radius, double angle1, double angle2) {
    while (angle2 < angle1) angle2 += 2 * kPi;
    arcForward(xc, yc, radius, angle1, angle2);
  }

 private:
  Point map(double x, double y) const { return {x + origin_.x, y + origin_.y}; }

  // z2d compares the canvas-space current point with the cell-space start.
  void arcLineTo(double x, double y) {
    if (hasCurrent_ && current_.x == x && current_.y == y) return;
    lineTo(x, y);
  }

  void arcSegment(double xc, double yc, double radius, double a, double b) {
    const double rSinA = radius * std::sin(a);
    const double rCosA = radius * std::cos(a);
    const double rSinB = radius * std::sin(b);
    const double rCosB = radius * std::cos(b);
    const double h = 4.0 / 3.0 * std::tan((b - a) / 4.0);
    curveTo(xc + rCosA - h * rSinA, yc + rSinA + h * rCosA, xc + rCosB + h * rSinB, yc + rSinB - h * rCosB,
            xc + rCosB, yc + rSinB);
  }

  void arcForward(double xc, double yc, double radius, double amin, double amax) {
    if (amax - amin > kPi) {
      const double amid = amin + (amax - amin) / 2.0;
      arcForward(xc, yc, radius, amin, amid);
      arcForward(xc, yc, radius, amid, amax);
    } else if (amax != amin) {
      int segments = static_cast<int>(std::ceil(std::abs(amax - amin) / arcMaxAngle(kTolerance / radius)));
      const double step = (amax - amin) / segments;
      segments -= 1;
      arcLineTo(xc + radius * std::cos(amin), yc + radius * std::sin(amin));
      for (int i = 0; i < segments; ++i) {
        arcSegment(xc, yc, radius, amin, amin + step);
        amin += step;
      }
      arcSegment(xc, yc, radius, amin, amax);
    } else {
      arcLineTo(xc + radius * std::cos(amin), yc + radius * std::sin(amin));
    }
  }

  Point origin_;
  Nodes nodes_;
  Point initial_{};
  Point current_{};
  bool hasCurrent_ = false;
};

// ---------------------------------------------------------------------------
// Rasterization

struct Edge {
  double top;
  double bottom;
  double xTop;
  double xInc;
  int dir;
};

class Polygon {
 public:
  explicit Polygon(int samples) : samples_(samples) {}

  int samples() const { return samples_; }
  const std::vector<Edge>& edges() const { return edges_; }
  double top() const { return top_; }
  double bottom() const { return bottom_; }
  double left() const { return left_; }
  double right() const { return right_; }

  void addEdge(Point p0, Point p1) {
    const double x0 = p0.x * samples_;
    const double y0 = p0.y * samples_;
    const double x1 = p1.x * samples_;
    const double y1 = p1.y * samples_;
    Edge edge;
    if (y0 < y1) {
      edge = {y0, y1, x0, (x1 - x0) / (y1 - y0), -1};
    } else if (y0 > y1) {
      edge = {y1, y0, x1, (x0 - x1) / (y0 - y1), 1};
    } else {
      return;
    }
    const double l = std::min(x0, x1);
    const double r = std::max(x0, x1);
    if (edges_.empty()) {
      top_ = edge.top;
      bottom_ = edge.bottom;
      left_ = l;
      right_ = r;
    } else {
      top_ = std::min(top_, edge.top);
      bottom_ = std::max(bottom_, edge.bottom);
      left_ = std::min(left_, l);
      right_ = std::max(right_, r);
    }
    edges_.push_back(edge);
  }

  void addContour(const std::vector<Point>& points) {
    for (size_t i = 0; i < points.size(); ++i) {
      addEdge(points[i], points[i + 1 == points.size() ? 0 : i + 1]);
    }
  }

 private:
  int samples_;
  std::vector<Edge> edges_;
  double top_ = 0;
  double bottom_ = 0;
  double left_ = 0;
  double right_ = 0;
};

void polygonForFill(const Nodes& nodes, Polygon& poly) {
  Point first{};
  Point last{};
  size_t count = 0;
  const auto lineTo = [&](Point p) {
    if (p == last) return;
    poly.addEdge(last, p);
    last = p;
    ++count;
  };
  for (size_t i = 0; i < nodes.size(); ++i) {
    const PathNode& node = nodes[i];
    switch (node.kind) {
      case NodeKind::MoveTo:
        if (i == nodes.size() - 1) return;
        first = last = node.p1;
        count = 1;
        break;
      case NodeKind::LineTo:
        if (count == 0) return;
        lineTo(node.p1);
        break;
      case NodeKind::CurveTo:
        if (count == 0) return;
        flattenCurve(last, node.p1, node.p2, node.p3, lineTo);
        break;
      case NodeKind::Close:
        if (count >= 3 && !(last == first)) {
          poly.addEdge(last, first);
          last = first;
          ++count;
        }
        break;
    }
  }
}

// ---------------------------------------------------------------------------
// Stroking. The stroke is the non-zero union of one quad per segment and one
// fan per join and round cap, which covers what z2d's stroke outline covers.

enum class Cap : uint8_t { Butt, Round };
enum class Join : uint8_t { Miter, Round, Bevel };

struct StrokeStyle {
  double width;
  Cap cap = Cap::Butt;
  Join join = Join::Miter;
};

class Stroker {
 public:
  Stroker(Polygon& out, const StrokeStyle& style)
      : out_(out),
        thickness_(std::max(style.width, 0.00390625)),
        halfWidth_(thickness_ / 2),
        cap_(style.width >= 2 ? style.cap : Cap::Butt),
        join_(style.width >= 2 ? style.join : Join::Miter) {}

  void run(const Nodes& nodes) {
    for (const PathNode& node : nodes) {
      switch (node.kind) {
        case NodeKind::MoveTo:
          if (!points_.empty()) finishOpen();
          points_.assign(1, node.p1);
          joins_.assign(1, join_);
          break;
        case NodeKind::LineTo:
          addPoint(node.p1, join_);
          break;
        case NodeKind::CurveTo:
          if (points_.empty()) return;
          flattenCurve(points_.back(), node.p1, node.p2, node.p3, [&](Point p) { addPoint(p, Join::Round); });
          break;
        case NodeKind::Close:
          closeSubpath();
          points_.clear();
          joins_.clear();
          break;
      }
    }
    finishOpen();
  }

 private:
  // joins_[i] is the join at points_[i - 1], set by the node that added points_[i].
  void addPoint(Point p, Join join) {
    if (points_.empty() || p == points_.back()) return;
    points_.push_back(p);
    joins_.push_back(join);
  }

  void plotInterior() {
    const size_t n = points_.size();
    for (size_t i = 0; i + 1 < n; ++i) segment(points_[i], points_[i + 1]);
    for (size_t i = 1; i + 1 < n; ++i) join(points_[i - 1], points_[i], points_[i + 1], joins_[i + 1]);
  }

  void finishOpen() {
    const size_t n = points_.size();
    if (n < 2) return;
    plotInterior();
    roundCap(Face(points_[1], points_[0], halfWidth_));
    roundCap(Face(points_[n - 2], points_[n - 1], halfWidth_));
  }

  void closeSubpath() {
    const size_t n = points_.size();
    if (n == 1) {
      if (cap_ == Cap::Round) {
        scratch_.clear();
        for (const PenVertex& v : pen()) scratch_.push_back({points_[0].x + v.point.x, points_[0].y + v.point.y});
        piece();
      }
      return;
    }
    if (n == 2) {
      finishOpen();
      return;
    }
    if (n < 3) return;
    plotInterior();
    const Point first = points_[0];
    const Point last = points_[n - 1];
    if (!(last == first)) {
      segment(last, first);
      join(points_[n - 2], last, first, join_);
      join(last, first, points_[1], join_);
    } else {
      join(points_[n - 2], first, points_[1], join_);
    }
  }

  void segment(Point a, Point b) {
    const Face f(a, b, halfWidth_);
    piece({f.p0cw, f.p1cw, f.p1ccw, f.p0ccw});
  }

  void join(Point p0, Point p1, Point p2, Join mode) {
    if (p0 == p1 || p1 == p2) return;
    const Face in(p0, p1, halfWidth_);
    const Face out(p1, p2, halfWidth_);
    const int cmp = in.slope.compare(out.slope);
    if (cmp == 0) return;
    const bool clockwise = cmp < 0;
    const Point inOuter = clockwise ? in.p1ccw : in.p1cw;
    const Point outOuter = clockwise ? out.p0ccw : out.p0cw;
    switch (mode) {
      case Join::Miter:
        if (miterWithinLimit(in.slope, out.slope)) {
          piece({p1, inOuter, miterPoint(in, out, clockwise), outOuter});
          return;
        }
        piece({p1, inOuter, outOuter});
        return;
      case Join::Bevel:
        piece({p1, inOuter, outOuter});
        return;
      case Join::Round:
        scratch_.assign({p1, inOuter});
        forEachPenVertex(pen(), in.slope, out.slope, clockwise,
                         [&](Point v) { scratch_.push_back({p1.x + v.x, p1.y + v.y}); });
        scratch_.push_back(outOuter);
        piece();
        return;
    }
  }

  void roundCap(const Face& f) {
    if (cap_ != Cap::Round) return;
    scratch_.assign({f.p1, f.p1ccw});
    forEachPenVertex(pen(), f.slope, Slope{-f.slope.dx, -f.slope.dy}, true,
                     [&](Point v) { scratch_.push_back({f.p1.x + v.x, f.p1.y + v.y}); });
    scratch_.push_back(f.p1cw);
    piece();
  }

  void piece(std::initializer_list<Point> points) {
    scratch_.assign(points);
    piece();
  }

  // Adds scratch_ as a counter-clockwise contour.
  void piece() {
    double area = 0;
    for (size_t i = 0; i < scratch_.size(); ++i) {
      const Point a = scratch_[i];
      const Point b = scratch_[i + 1 == scratch_.size() ? 0 : i + 1];
      area += a.x * b.y - b.x * a.y;
    }
    if (std::abs(area) < 1e-12) return;
    if (area < 0) std::reverse(scratch_.begin(), scratch_.end());
    out_.addContour(scratch_);
  }

  const std::vector<PenVertex>& pen() {
    if (pen_.empty()) pen_ = makePen(thickness_);
    return pen_;
  }

  Polygon& out_;
  double thickness_;
  double halfWidth_;
  Cap cap_;
  Join join_;
  std::vector<PenVertex> pen_;
  std::vector<Point> points_;
  std::vector<Join> joins_;
  std::vector<Point> scratch_;
};

// ---------------------------------------------------------------------------
// Offsetting (z2d Path.offset): flattens, merges collinear segments and moves
// every segment by `offset` toward the side the contour turns to when negative.

struct OffsetSegment {
  Point p0;
  Point p1;
  Slope slope;
  int orientation = 0;  // 1 clockwise, -1 counter-clockwise, 0 unknown.

  OffsetSegment(Point a, Point b) : p0(a), p1(b), slope(Slope::between(a, b).normalized()) {}
};

struct OffsetContour {
  std::vector<OffsetSegment> segments;
  bool closed = false;

  void plot(Point p) {
    OffsetSegment& prev = segments.back();
    OffsetSegment current(prev.p1, p);
    const int cmp = prev.slope.compareLinear(current.slope);
    if (cmp == 0) {
      prev.p1 = p;
      return;
    }
    current.orientation = cmp < 0 ? 1 : -1;
    if (segments.size() == 1) segments[0].orientation = current.orientation;
    segments.push_back(current);
  }

  void close() {
    const OffsetSegment prev = segments.back();
    if (!(prev.p1 == segments[0].p0)) {
      OffsetSegment current(prev.p1, segments[0].p0);
      const int cmp = prev.slope.compareLinear(current.slope);
      if (cmp == 0) {
        segments.back().p1 = segments[0].p0;
      } else {
        current.orientation = cmp < 0 ? 1 : -1;
        segments.push_back(current);
      }
    }
    closed = true;
    segments[0].orientation = segments.back().slope.compareLinear(segments[0].slope) < 0 ? 1 : -1;
  }

  void alignSegments() {
    size_t start = 0;
    for (size_t i = 0; i < segments.size(); ++i) {
      if (segments[i].p0.x < segments[start].p0.x) start = i;
    }
    std::rotate(segments.begin(), segments.begin() + start, segments.end());
  }
};

std::vector<OffsetContour> offsetInput(const Nodes& nodes) {
  std::vector<OffsetContour> contours;
  OffsetContour current;
  Point last{};
  size_t count = 0;
  const auto lineTo = [&](Point p) {
    if (p == last) return;
    if (current.segments.empty()) {
      current.segments.emplace_back(last, p);
    } else {
      current.plot(p);
    }
    last = p;
    ++count;
  };
  for (size_t i = 0; i < nodes.size(); ++i) {
    const PathNode& node = nodes[i];
    switch (node.kind) {
      case NodeKind::MoveTo:
        if (!current.segments.empty()) {
          contours.push_back(std::move(current));
          current = {};
          count = 0;
        }
        if (i == nodes.size() - 1) break;
        last = node.p1;
        ++count;
        break;
      case NodeKind::LineTo:
        if (count == 0) return contours;
        lineTo(node.p1);
        break;
      case NodeKind::CurveTo:
        if (count == 0) return contours;
        flattenCurve(last, node.p1, node.p2, node.p3, lineTo);
        break;
      case NodeKind::Close:
        if (count >= 2) {
          current.close();
          contours.push_back(std::move(current));
          current = {};
          count = 0;
        }
        break;
    }
  }
  if (!current.segments.empty()) contours.push_back(std::move(current));
  return contours;
}

Point offsetPoint(Point p, Slope s, double offset, bool clockwise) {
  const double xo = -s.dy * offset;
  const double yo = s.dx * offset;
  return clockwise ? Point{p.x - xo, p.y - yo} : Point{p.x + xo, p.y + yo};
}

Point offsetJoint(const OffsetSegment& in, const OffsetSegment& out, double offset, bool clockwise) {
  const Point a = offsetPoint(in.p1, in.slope, offset, clockwise);
  const Point b = offsetPoint(out.p0, out.slope, offset, clockwise);
  const double div = in.slope.dx * out.slope.dy - in.slope.dy * out.slope.dx;
  const double t = ((b.x - a.x) * out.slope.dy - (b.y - a.y) * out.slope.dx) / div;
  return {a.x + t * in.slope.dx, a.y + t * in.slope.dy};
}

Nodes offsetNodes(const Nodes& nodes, double offset) {
  Nodes result;
  std::vector<Point> points;
  for (OffsetContour& contour : offsetInput(nodes)) {
    const auto& segs = contour.segments;
    points.clear();
    if (contour.closed) {
      contour.alignSegments();
      const bool clockwise = segs[0].orientation == 1;
      points.push_back(offsetJoint(segs.back(), segs[0], offset, clockwise));
      for (size_t i = 1; i < segs.size(); ++i) points.push_back(offsetJoint(segs[i - 1], segs[i], offset, clockwise));
    } else if (segs[0].orientation == 0) {
      points.push_back(offsetPoint(segs[0].p0, segs[0].slope, offset, true));
      points.push_back(offsetPoint(segs[0].p1, segs[0].slope, offset, true));
    } else {
      const bool clockwise = segs[0].orientation == 1;
      points.push_back(offsetPoint(segs[0].p0, segs[0].slope, offset, clockwise));
      for (size_t i = 1; i < segs.size(); ++i) points.push_back(offsetJoint(segs[i - 1], segs[i], offset, clockwise));
      points.push_back(offsetPoint(segs.back().p1, segs.back().slope, offset, clockwise));
    }
    if (points.size() <= 1) continue;
    if (result.empty() || result.back().kind != NodeKind::MoveTo || !(result.back().p1 == points[0])) {
      result.push_back({NodeKind::MoveTo, points[0]});
    }
    for (size_t i = 1; i < points.size(); ++i) result.push_back({NodeKind::LineTo, points[i]});
    if (contour.closed) {
      result.push_back({NodeKind::Close});
      result.push_back({NodeKind::MoveTo, points[0]});
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// Canvas: the cell plus a quarter cell of padding on every side, drawn in cell
// coordinates, trimmed to the drawn pixels on output.

class Canvas {
 public:
  Canvas(int width, int height)
      : padX_(width / 4),
        padY_(height / 4),
        width_(width + 2 * padX_),
        height_(height + 2 * padY_),
        pixels_(static_cast<size_t>(width_) * height_, 0) {}

  int padX() const { return padX_; }
  int padY() const { return padY_; }

  Path path() const { return Path({static_cast<double>(padX_), static_cast<double>(padY_)}); }

  void pixel(int x, int y, uint8_t value) {
    x += padX_;
    y += padY_;
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return;
    pixels_[static_cast<size_t>(y) * width_ + x] = value;
  }

  void rect(int x, int y, int w, int h, uint8_t value) {
    for (int py = y; py < y + h; ++py) {
      for (int px = x; px < x + w; ++px) pixel(px, py, value);
    }
  }

  void box(int x0, int y0, int x1, int y1, uint8_t value) {
    rect(std::min(x0, x1), std::min(y0, y1), std::abs(x1 - x0), std::abs(y1 - y0), value);
  }

  void fill(const Path& path, uint8_t value, int samples = 4) {
    Polygon poly(samples);
    polygonForFill(path.nodes(), poly);
    composite(poly, value);
  }

  void stroke(const Path& path, const StrokeStyle& style, uint8_t value) { strokeNodes(path.nodes(), style, value); }

  // Strokes inside the path: offset half the width toward the contour's turns.
  void innerStroke(const Path& path, const StrokeStyle& style, uint8_t value) {
    strokeNodes(offsetNodes(path.nodes(), -style.width / 2), style, value);
  }

  void line(Point p0, Point p1, double thickness) {
    Path p = path();
    p.moveTo(p0.x, p0.y);
    p.lineTo(p1.x, p1.y);
    stroke(p, {thickness}, kOn);
  }

  void triangle(Point p0, Point p1, Point p2, uint8_t value) {
    Path p = path();
    p.moveTo(p0.x, p0.y);
    p.lineTo(p1.x, p1.y);
    p.lineTo(p2.x, p2.y);
    p.close();
    fill(p, value);
  }

  void invert() {
    for (uint8_t& v : pixels_) v = 255 - v;
  }

  void flipHorizontal() {
    for (int y = 0; y < height_; ++y) {
      const auto row = pixels_.begin() + static_cast<ptrdiff_t>(y) * width_;
      std::reverse(row, row + width_);
    }
    std::swap(clipLeft_, clipRight_);
  }

  void clipToCell() {
    clipLeft_ = clipRight_ = padX_;
    clipTop_ = clipBottom_ = padY_;
  }

  // `drawnHeight` differs from the cell height for full-height cursors, which
  // are centered on the cell.
  SpriteBitmap toBitmap(int cellHeight, int drawnHeight) {
    trim();
    const int w = sat(sat(width_, clipLeft_), clipRight_);
    const int h = sat(sat(height_, clipTop_), clipBottom_);
    if (w == 0 || h == 0) return {};
    SpriteBitmap bitmap;
    bitmap.width = w;
    bitmap.height = h;
    bitmap.left = clipLeft_ - padX_;
    const int diff = cellHeight - drawnHeight;
    bitmap.top = clipTop_ - padY_ + diff - diff / 2;
    bitmap.pixels.resize(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; ++y) {
      const auto src = pixels_.begin() + static_cast<ptrdiff_t>(y + clipTop_) * width_ + clipLeft_;
      std::copy(src, src + w, bitmap.pixels.begin() + static_cast<ptrdiff_t>(y) * w);
    }
    return bitmap;
  }

 private:
  uint8_t at(int x, int y) const { return pixels_[static_cast<size_t>(y) * width_ + x]; }

  void strokeNodes(const Nodes& nodes, const StrokeStyle& style, uint8_t value) {
    Polygon poly(4);
    Stroker(poly, style).run(nodes);
    composite(poly, value);
  }

  bool inBox(const Polygon& poly) const {
    const double s = poly.samples();
    if (poly.right() <= 0.0 || poly.bottom() <= 0.0) return false;
    const int sx = static_cast<int>(std::floor(poly.left() / s));
    const int sy = static_cast<int>(std::floor(poly.top() / s));
    const int pw = static_cast<int>(std::ceil(poly.right() / s)) - sx;
    const int ph = static_cast<int>(std::ceil(poly.bottom() / s)) - sy;
    if (pw <= 0 || ph <= 0) return false;
    if (sx + pw < 0 || sy + ph < 0) return false;
    return sx < width_ && sy < height_;
  }

  // Non-zero scanline fill with `samples` x `samples` samples per pixel,
  // composited source-over at `value`.
  void composite(const Polygon& poly, uint8_t value) {
    if (poly.edges().empty() || !inBox(poly)) return;
    const int s = poly.samples();
    const int full = s * s;
    const int startY = std::clamp(static_cast<int>(std::floor(poly.top() / s)), 0, height_ - 1);
    const int endY = std::clamp(static_cast<int>(std::ceil(poly.bottom() / s)), startY, height_ - 1);
    const int startX = std::clamp(static_cast<int>(std::floor(poly.left() / s)), 0, width_ - 1);
    const int endX = std::clamp(static_cast<int>(std::ceil(poly.right() / s)), startX, width_);
    const int drawWidth = endX - startX;
    const int startXScaled = startX * s;
    const int drawWidthScaled = drawWidth * s;

    std::vector<int> coverage(drawWidth);
    std::vector<std::pair<int, int>> crossings;
    std::vector<int> spans;
    const auto addSpan = [&](int x0, int x1) {
      const int first = x0 / s;
      const int last = (x1 - 1) / s;
      if (first == last) {
        coverage[first] += x1 - x0;
        return;
      }
      coverage[first] += (first + 1) * s - x0;
      for (int i = first + 1; i < last; ++i) coverage[i] += s;
      coverage[last] += x1 - last * s;
    };

    for (int y = startY; y <= endY; ++y) {
      std::fill(coverage.begin(), coverage.end(), 0);
      for (int sub = 0; sub < s; ++sub) {
        const double mid = y * s + sub + 0.5;
        crossings.clear();
        for (const Edge& e : poly.edges()) {
          if (e.top < mid && e.bottom >= mid) {
            crossings.emplace_back(static_cast<int>(std::round(e.xTop + e.xInc * (mid - e.top))), e.dir);
          }
        }
        std::stable_sort(crossings.begin(), crossings.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        spans.clear();
        int winding = 0;
        for (const auto& [x, dir] : crossings) {
          if (winding == 0) {
            winding += dir;
            spans.push_back(x);
          } else {
            winding += dir;
            if (winding == 0) spans.push_back(x);
          }
        }
        int xMin = 0;
        for (size_t i = 0; i + 1 < spans.size(); i += 2) {
          const int x0 = std::max(xMin, spans[i] - startXScaled);
          if (x0 >= drawWidthScaled) break;
          const int x1 = std::clamp(spans[i + 1] - startXScaled, x0, drawWidthScaled);
          if (x1 > x0) addSpan(x0, x1);
          xMin = x1;
        }
      }
      uint8_t* row = pixels_.data() + static_cast<size_t>(y) * width_ + startX;
      for (int i = 0; i < drawWidth; ++i) {
        const int c = std::min(coverage[i], full);
        if (c == 0) continue;
        int src = value;
        if (c != full) {
          const int opacity = s == 4 ? std::clamp(c * 16 - 1, 0, 255) : (c * 255 + full / 2) / full;
          src = value * opacity / 255;
        }
        row[i] = static_cast<uint8_t>(src + row[i] - src * row[i] / 255);
      }
    }
  }

  void trim() {
    while (clipTop_ < height_ - clipBottom_) {
      if (rowInked(clipTop_)) break;
      ++clipTop_;
    }
    while (clipBottom_ < height_ - clipTop_) {
      if (rowInked(sat(height_ - clipBottom_, 1))) break;
      ++clipBottom_;
    }
    while (clipLeft_ < width_ - clipRight_) {
      if (columnInked(clipLeft_)) break;
      ++clipLeft_;
    }
    while (clipRight_ < width_ - clipLeft_) {
      if (columnInked(sat(width_ - clipRight_, 1))) break;
      ++clipRight_;
    }
  }

  bool rowInked(int y) const {
    for (int x = clipLeft_; x < width_ - clipRight_; ++x) {
      if (at(x, y) != 0) return true;
    }
    return false;
  }

  bool columnInked(int x) const {
    for (int y = clipTop_; y < height_ - clipBottom_; ++y) {
      if (at(x, y) != 0) return true;
    }
    return false;
  }

  int padX_;
  int padY_;
  int width_;
  int height_;
  std::vector<uint8_t> pixels_;
  int clipTop_ = 0;
  int clipLeft_ = 0;
  int clipRight_ = 0;
  int clipBottom_ = 0;
};

// ---------------------------------------------------------------------------
// Shared drawing helpers (draw/common.zig)

struct Draw {
  uint32_t cp;
  Canvas& c;
  // The canvas size: cellSpan cells wide, cell (or cursor) height tall.
  int width;
  int height;
  const CellMetrics& m;
};

enum class Thickness : uint8_t { SuperLight, Light, Heavy };

int px(Thickness t, int base) {
  switch (t) {
    case Thickness::SuperLight:
      return std::max(base / 2, 1);
    case Thickness::Light:
      return base;
    case Thickness::Heavy:
      return base * 2;
  }
  return base;
}

enum class Corner : uint8_t { TL, TR, BL, BR };
enum class Edge4 : uint8_t { Top, Left, Bottom, Right };

enum class HAlign : uint8_t { Left, Right, Center };
enum class VAlign : uint8_t { Top, Bottom, Middle };

struct Align {
  HAlign h;
  VAlign v;
};

constexpr Align kUpper{HAlign::Center, VAlign::Top};
constexpr Align kLower{HAlign::Center, VAlign::Bottom};
constexpr Align kLeft{HAlign::Left, VAlign::Middle};
constexpr Align kRight{HAlign::Right, VAlign::Middle};
constexpr Align kCenter{HAlign::Center, VAlign::Middle};
constexpr Align kUpperLeft{HAlign::Left, VAlign::Top};
constexpr Align kUpperRight{HAlign::Right, VAlign::Top};
constexpr Align kLowerLeft{HAlign::Left, VAlign::Bottom};
constexpr Align kLowerRight{HAlign::Right, VAlign::Bottom};

double alignX(HAlign h, double width) {
  switch (h) {
    case HAlign::Left:
      return 0;
    case HAlign::Right:
      return width;
    case HAlign::Center:
      return width / 2;
  }
  return 0;
}

double alignY(VAlign v, double height) {
  switch (v) {
    case VAlign::Top:
      return 0;
    case VAlign::Bottom:
      return height;
    case VAlign::Middle:
      return height / 2;
  }
  return 0;
}

constexpr double kEighth = 0.125;
constexpr double kQuarter = 0.25;
constexpr double kThird = 1.0 / 3.0;
constexpr double kThreeEighths = 0.375;
constexpr double kHalf = 0.5;
constexpr double kFiveEighths = 0.625;
constexpr double kTwoThirds = 2.0 / 3.0;
constexpr double kThreeQuarters = 0.75;
constexpr double kSevenEighths = 0.875;

// Fraction.min / Fraction.max: the min edge rounds from the far side so that
// adjacent fills meet without gaps or overlap.
int fracMin(double f, int size) { return static_cast<int>(size - std::round((1.0 - f) * size)); }
int fracMax(double f, int size) { return static_cast<int>(std::round(f * size)); }

void fillFrac(const Draw& d, double x0, double x1, double y0, double y1) {
  d.c.box(fracMin(x0, d.m.cellWidth), fracMin(y0, d.m.cellHeight), fracMax(x1, d.m.cellWidth),
          fracMax(y1, d.m.cellHeight), kOn);
}

void hline(Canvas& c, int x1, int x2, int y, int thickness) { c.box(x1, y, x2, y + thickness, kOn); }
void vline(Canvas& c, int y1, int y2, int x, int thickness) { c.box(x, y1, x + thickness, y2, kOn); }

void hlineMiddle(const Draw& d, Thickness t) {
  const int thick = px(t, d.m.boxThickness);
  hline(d.c, 0, d.m.cellWidth, sat(d.m.cellHeight, thick) / 2, thick);
}

void vlineMiddle(const Draw& d, Thickness t) {
  const int thick = px(t, d.m.boxThickness);
  vline(d.c, 0, d.m.cellHeight, sat(d.m.cellWidth, thick) / 2, thick);
}

// ---------------------------------------------------------------------------
// Block Elements U+2580..U+259F (draw/block.zig)

void blockShade(const Draw& d, Align align, double fw, double fh, uint8_t shade) {
  const int w = static_cast<int>(std::round(d.m.cellWidth * fw));
  const int h = static_cast<int>(std::round(d.m.cellHeight * fh));
  const int x = align.h == HAlign::Left ? 0 : align.h == HAlign::Right ? d.m.cellWidth - w : (d.m.cellWidth - w) / 2;
  const int y = align.v == VAlign::Top ? 0 : align.v == VAlign::Bottom ? d.m.cellHeight - h : (d.m.cellHeight - h) / 2;
  d.c.rect(x, y, w, h, shade);
}

void block(const Draw& d, Align align, double fw, double fh) { blockShade(d, align, fw, fh, kOn); }

void fullBlockShade(const Draw& d, uint8_t shade) { d.c.box(0, 0, d.m.cellWidth, d.m.cellHeight, shade); }

void quadrants(const Draw& d, bool tl, bool tr, bool bl, bool br) {
  if (tl) fillFrac(d, 0, kHalf, 0, kHalf);
  if (tr) fillFrac(d, kHalf, 1, 0, kHalf);
  if (bl) fillFrac(d, 0, kHalf, kHalf, 1);
  if (br) fillFrac(d, kHalf, 1, kHalf, 1);
}

void draw2580_259F(const Draw& d) {
  switch (d.cp) {
    case 0x2580: return block(d, kUpper, 1, kHalf);
    case 0x2581: return block(d, kLower, 1, kEighth);
    case 0x2582: return block(d, kLower, 1, kQuarter);
    case 0x2583: return block(d, kLower, 1, kThreeEighths);
    case 0x2584: return block(d, kLower, 1, kHalf);
    case 0x2585: return block(d, kLower, 1, kFiveEighths);
    case 0x2586: return block(d, kLower, 1, kThreeQuarters);
    case 0x2587: return block(d, kLower, 1, kSevenEighths);
    case 0x2588: return fullBlockShade(d, kOn);
    case 0x2589: return block(d, kLeft, kSevenEighths, 1);
    case 0x258A: return block(d, kLeft, kThreeQuarters, 1);
    case 0x258B: return block(d, kLeft, kFiveEighths, 1);
    case 0x258C: return block(d, kLeft, kHalf, 1);
    case 0x258D: return block(d, kLeft, kThreeEighths, 1);
    case 0x258E: return block(d, kLeft, kQuarter, 1);
    case 0x258F: return block(d, kLeft, kEighth, 1);
    case 0x2590: return block(d, kRight, kHalf, 1);
    case 0x2591: return fullBlockShade(d, kShadeLight);
    case 0x2592: return fullBlockShade(d, kShadeMedium);
    case 0x2593: return fullBlockShade(d, kShadeDark);
    case 0x2594: return block(d, kUpper, 1, kEighth);
    case 0x2595: return block(d, kRight, kEighth, 1);
    case 0x2596: return quadrants(d, false, false, true, false);
    case 0x2597: return quadrants(d, false, false, false, true);
    case 0x2598: return quadrants(d, true, false, false, false);
    case 0x2599: return quadrants(d, true, false, true, true);
    case 0x259A: return quadrants(d, true, false, false, true);
    case 0x259B: return quadrants(d, true, true, true, false);
    case 0x259C: return quadrants(d, true, true, false, true);
    case 0x259D: return quadrants(d, false, true, false, false);
    case 0x259E: return quadrants(d, false, true, true, false);
    case 0x259F: return quadrants(d, false, true, true, true);
  }
}

// ---------------------------------------------------------------------------
// Box Drawing U+2500..U+257F (draw/box.zig)

enum class Stroke : uint8_t { None, Light, Heavy, Double };

struct Lines {
  Stroke up = Stroke::None;
  Stroke right = Stroke::None;
  Stroke down = Stroke::None;
  Stroke left = Stroke::None;
};

void linesChar(const Draw& d, Lines l) {
  using enum Stroke;
  const CellMetrics& m = d.m;
  Canvas& c = d.c;
  const int light = px(Thickness::Light, m.boxThickness);
  const int heavy = px(Thickness::Heavy, m.boxThickness);

  const int hLightTop = sat(m.cellHeight, light) / 2;
  const int hLightBottom = hLightTop + light;
  const int hHeavyTop = sat(m.cellHeight, heavy) / 2;
  const int hHeavyBottom = hHeavyTop + heavy;
  const int hDoubleTop = sat(hLightTop, light);
  const int hDoubleBottom = hLightBottom + light;

  const int vLightLeft = sat(m.cellWidth, light) / 2;
  const int vLightRight = vLightLeft + light;
  const int vHeavyLeft = sat(m.cellWidth, heavy) / 2;
  const int vHeavyRight = vHeavyLeft + heavy;
  const int vDoubleLeft = sat(vLightLeft, light);
  const int vDoubleRight = vLightRight + light;

  const int upBottom = (l.left == Heavy || l.right == Heavy) ? hHeavyBottom
                       : (l.left != l.right || l.down == l.up)
                           ? ((l.left == Double || l.right == Double) ? hDoubleBottom : hLightBottom)
                       : (l.left == None && l.right == None) ? hLightBottom
                                                             : hLightTop;

  const int downTop = (l.left == Heavy || l.right == Heavy) ? hHeavyTop
                      : (l.left != l.right || l.up == l.down)
                          ? ((l.left == Double || l.right == Double) ? hDoubleTop : hLightTop)
                      : (l.left == None && l.right == None) ? hLightTop
                                                            : hLightBottom;

  const int leftRight = (l.up == Heavy || l.down == Heavy) ? vHeavyRight
                        : (l.up != l.down || l.left == l.right)
                            ? ((l.up == Double || l.down == Double) ? vDoubleRight : vLightRight)
                        : (l.up == None && l.down == None) ? vLightRight
                                                           : vLightLeft;

  const int rightLeft = (l.up == Heavy || l.down == Heavy) ? vHeavyLeft
                        : (l.up != l.down || l.right == l.left)
                            ? ((l.up == Double || l.down == Double) ? vDoubleLeft : vLightLeft)
                        : (l.up == None && l.down == None) ? vLightLeft
                                                           : vLightRight;

  switch (l.up) {
    case None:
      break;
    case Light:
      c.box(vLightLeft, 0, vLightRight, upBottom, kOn);
      break;
    case Heavy:
      c.box(vHeavyLeft, 0, vHeavyRight, upBottom, kOn);
      break;
    case Double: {
      const int leftBottom = l.left == Double ? hLightTop : upBottom;
      const int rightBottom = l.right == Double ? hLightTop : upBottom;
      c.box(vDoubleLeft, 0, vLightLeft, leftBottom, kOn);
      c.box(vLightRight, 0, vDoubleRight, rightBottom, kOn);
      break;
    }
  }

  switch (l.right) {
    case None:
      break;
    case Light:
      c.box(rightLeft, hLightTop, m.cellWidth, hLightBottom, kOn);
      break;
    case Heavy:
      c.box(rightLeft, hHeavyTop, m.cellWidth, hHeavyBottom, kOn);
      break;
    case Double: {
      const int topLeft = l.up == Double ? vLightRight : rightLeft;
      const int bottomLeft = l.down == Double ? vLightRight : rightLeft;
      c.box(topLeft, hDoubleTop, m.cellWidth, hLightTop, kOn);
      c.box(bottomLeft, hLightBottom, m.cellWidth, hDoubleBottom, kOn);
      break;
    }
  }

  switch (l.down) {
    case None:
      break;
    case Light:
      c.box(vLightLeft, downTop, vLightRight, m.cellHeight, kOn);
      break;
    case Heavy:
      c.box(vHeavyLeft, downTop, vHeavyRight, m.cellHeight, kOn);
      break;
    case Double: {
      const int leftTop = l.left == Double ? hLightBottom : downTop;
      const int rightTop = l.right == Double ? hLightBottom : downTop;
      c.box(vDoubleLeft, leftTop, vLightLeft, m.cellHeight, kOn);
      c.box(vLightRight, rightTop, vDoubleRight, m.cellHeight, kOn);
      break;
    }
  }

  switch (l.left) {
    case None:
      break;
    case Light:
      c.box(0, hLightTop, leftRight, hLightBottom, kOn);
      break;
    case Heavy:
      c.box(0, hHeavyTop, leftRight, hHeavyBottom, kOn);
      break;
    case Double: {
      const int topRight = l.up == Double ? vLightLeft : leftRight;
      const int bottomRight = l.down == Double ? vLightLeft : leftRight;
      c.box(0, hDoubleTop, topRight, hLightTop, kOn);
      c.box(0, hLightBottom, bottomRight, hDoubleBottom, kOn);
      break;
    }
  }
}

void lightDiagonalUpperRightToLowerLeft(const Draw& d) {
  const double fw = d.m.cellWidth;
  const double fh = d.m.cellHeight;
  const double sx = std::min(1.0, fw / fh);
  const double sy = std::min(1.0, fh / fw);
  d.c.line({fw + 0.5 * sx, -0.5 * sy}, {-0.5 * sx, fh + 0.5 * sy}, px(Thickness::Light, d.m.boxThickness));
}

void lightDiagonalUpperLeftToLowerRight(const Draw& d) {
  const double fw = d.m.cellWidth;
  const double fh = d.m.cellHeight;
  const double sx = std::min(1.0, fw / fh);
  const double sy = std::min(1.0, fh / fw);
  d.c.line({-0.5 * sx, -0.5 * sy}, {fw + 0.5 * sx, fh + 0.5 * sy}, px(Thickness::Light, d.m.boxThickness));
}

void lightDiagonalCross(const Draw& d) {
  lightDiagonalUpperRightToLowerLeft(d);
  lightDiagonalUpperLeftToLowerRight(d);
}

void boxArc(const Draw& d, Corner corner, Thickness thickness) {
  const int thick = px(thickness, d.m.boxThickness);
  const double fw = d.m.cellWidth;
  const double fh = d.m.cellHeight;
  const double ft = thick;
  const double cx = sat(d.m.cellWidth, thick) / 2 + ft / 2;
  const double cy = sat(d.m.cellHeight, thick) / 2 + ft / 2;
  const double r = std::min(fw, fh) / 2;
  const double s = 0.25;

  Path p = d.c.path();
  switch (corner) {
    case Corner::TL:
      p.moveTo(cx, 0);
      p.lineTo(cx, cy - r);
      p.curveTo(cx, cy - s * r, cx - s * r, cy, cx - r, cy);
      p.lineTo(0, cy);
      break;
    case Corner::TR:
      p.moveTo(cx, 0);
      p.lineTo(cx, cy - r);
      p.curveTo(cx, cy - s * r, cx + s * r, cy, cx + r, cy);
      p.lineTo(fw, cy);
      break;
    case Corner::BL:
      p.moveTo(cx, fh);
      p.lineTo(cx, cy + r);
      p.curveTo(cx, cy + s * r, cx - s * r, cy, cx - r, cy);
      p.lineTo(0, cy);
      break;
    case Corner::BR:
      p.moveTo(cx, fh);
      p.lineTo(cx, cy + r);
      p.curveTo(cx, cy + s * r, cx + s * r, cy, cx + r, cy);
      p.lineTo(fw, cy);
      break;
  }
  d.c.stroke(p, {ft}, kOn);
}

void dashHorizontal(const Draw& d, int count, int thick, int desiredGap) {
  const int cellWidth = d.m.cellWidth;
  const int gapCount = count;
  if (cellWidth < count + gapCount) {
    hlineMiddle(d, Thickness::Light);
    return;
  }
  const int gapWidth = std::min(desiredGap, cellWidth / (2 * count));
  const int totalDashWidth = cellWidth - gapCount * gapWidth;
  const int dashWidth = totalDashWidth / count;
  int extra = totalDashWidth % count;
  const int y = sat(d.m.cellHeight, thick) / 2;
  int x = gapWidth / 2;
  for (int i = 0; i < count; ++i) {
    int x1 = x + dashWidth;
    if (extra > 0) {
      --extra;
      ++x1;
    }
    hline(d.c, x, x1, y, thick);
    x = x1 + gapWidth;
  }
}

void dashVertical(const Draw& d, int count, int thick, int desiredGap) {
  const int cellHeight = d.m.cellHeight;
  const int gapCount = count;
  if (cellHeight < count + gapCount) {
    vlineMiddle(d, Thickness::Light);
    return;
  }
  const int gapHeight = std::min(desiredGap, cellHeight / (2 * count));
  const int totalDashHeight = cellHeight - gapCount * gapHeight;
  const int dashHeight = totalDashHeight / count;
  int extra = totalDashHeight % count;
  const int x = sat(d.m.cellWidth, thick) / 2;
  int y = 0;
  for (int i = 0; i < count; ++i) {
    int y1 = y + dashHeight;
    if (extra > 0) {
      --extra;
      ++y1;
    }
    vline(d.c, y, y1, x, thick);
    y = y1 + gapHeight;
  }
}

// up | right << 2 | down << 4 | left << 6, two bits per Stroke; 0 for the
// code points drawn otherwise.
constexpr std::array<uint8_t, 128> kBoxLines = {
    0x44, 0x88, 0x11, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x14, 0x18, 0x24, 0x28,
    0x50, 0x90, 0x60, 0xA0, 0x05, 0x09, 0x06, 0x0A, 0x41, 0x81, 0x42, 0x82, 0x15, 0x19, 0x16, 0x25,
    0x26, 0x1A, 0x29, 0x2A, 0x51, 0x91, 0x52, 0x61, 0x62, 0x92, 0xA1, 0xA2, 0x54, 0x94, 0x58, 0x98,
    0x64, 0xA4, 0x68, 0xA8, 0x45, 0x85, 0x49, 0x89, 0x46, 0x86, 0x4A, 0x8A, 0x55, 0x95, 0x59, 0x99,
    0x56, 0x65, 0x66, 0x96, 0x5A, 0xA5, 0x69, 0x9A, 0xA9, 0xA6, 0x6A, 0xAA, 0x00, 0x00, 0x00, 0x00,
    0xCC, 0x33, 0x1C, 0x34, 0x3C, 0xD0, 0x70, 0xF0, 0x0D, 0x07, 0x0F, 0xC1, 0x43, 0xC3, 0x1D, 0x37,
    0x3F, 0xD1, 0x73, 0xF3, 0xDC, 0x74, 0xFC, 0xCD, 0x47, 0xCF, 0xDD, 0x77, 0xFF, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x40, 0x01, 0x04, 0x10, 0x80, 0x02, 0x08, 0x20, 0x48, 0x21, 0x84, 0x12,
};

void draw2500_257F(const Draw& d) {
  const uint8_t packed = kBoxLines[d.cp - 0x2500];
  if (packed != 0) {
    linesChar(d, {static_cast<Stroke>(packed & 3), static_cast<Stroke>((packed >> 2) & 3),
                  static_cast<Stroke>((packed >> 4) & 3), static_cast<Stroke>((packed >> 6) & 3)});
    return;
  }
  const int light = px(Thickness::Light, d.m.boxThickness);
  const int heavy = px(Thickness::Heavy, d.m.boxThickness);
  const int gap = std::max(4, light);
  switch (d.cp) {
    case 0x2504: return dashHorizontal(d, 3, light, gap);
    case 0x2505: return dashHorizontal(d, 3, heavy, gap);
    case 0x2506: return dashVertical(d, 3, light, gap);
    case 0x2507: return dashVertical(d, 3, heavy, gap);
    case 0x2508: return dashHorizontal(d, 4, light, gap);
    case 0x2509: return dashHorizontal(d, 4, heavy, gap);
    case 0x250A: return dashVertical(d, 4, light, gap);
    case 0x250B: return dashVertical(d, 4, heavy, gap);
    case 0x254C: return dashHorizontal(d, 2, light, light);
    case 0x254D: return dashHorizontal(d, 2, heavy, heavy);
    case 0x254E: return dashVertical(d, 2, light, heavy);
    case 0x254F: return dashVertical(d, 2, heavy, heavy);
    case 0x256D: return boxArc(d, Corner::BR, Thickness::Light);
    case 0x256E: return boxArc(d, Corner::BL, Thickness::Light);
    case 0x256F: return boxArc(d, Corner::TL, Thickness::Light);
    case 0x2570: return boxArc(d, Corner::TR, Thickness::Light);
    case 0x2571: return lightDiagonalUpperRightToLowerLeft(d);
    case 0x2572: return lightDiagonalUpperLeftToLowerRight(d);
    case 0x2573: return lightDiagonalCross(d);
  }
}

// ---------------------------------------------------------------------------
// Braille Patterns U+2800..U+28FF (draw/braille.zig)

void draw2800_28FF(const Draw& d) {
  const int width = d.width;
  const int height = d.height;
  int w = std::min(width / 4, height / 8);
  int xSpacing = width / 4;
  int ySpacing = height / 8;
  int xMargin = xSpacing / 2;
  int yMargin = ySpacing / 2;
  int xLeft = width - 2 * xMargin - xSpacing - 2 * w;
  int yLeft = height - 2 * yMargin - 3 * ySpacing - 4 * w;

  if (xLeft >= 2 && yLeft >= 4 && w == 0) {
    w += 1;
    xLeft -= 2;
    yLeft -= 4;
  }
  if (xLeft >= 2 && xMargin == 0) {
    xMargin = 1;
    xLeft -= 2;
  }
  if (yLeft >= 2 && yMargin == 0) {
    yMargin = 1;
    yLeft -= 2;
  }
  if (xLeft >= 1) {
    xSpacing += 1;
    xLeft -= 1;
  }
  if (yLeft >= 3) {
    ySpacing += 1;
    yLeft -= 3;
  }
  if (xLeft >= 2) {
    xMargin += 1;
    xLeft -= 2;
  }
  if (yLeft >= 2) {
    yMargin += 1;
    yLeft -= 2;
  }
  if (xLeft >= 2 && yLeft >= 4) w += 1;

  const int x[2] = {xMargin, xMargin + w + xSpacing};
  const int y0 = yMargin;
  const int y1 = y0 + w + ySpacing;
  const int y2 = y1 + w + ySpacing;
  const int y3 = y2 + w + ySpacing;
  const int y[4] = {y0, y1, y2, y3};

  // Bits: tl ul ll tr ur lr bl br.
  static constexpr int kCol[8] = {0, 0, 0, 1, 1, 1, 0, 1};
  static constexpr int kRow[8] = {0, 1, 2, 0, 1, 2, 3, 3};
  const uint32_t bits = d.cp & 0xFF;
  for (int i = 0; i < 8; ++i) {
    if ((bits >> i) & 1) {
      const int dx = x[kCol[i]];
      const int dy = y[kRow[i]];
      d.c.box(dx, dy, dx + w, dy + w, kOn);
    }
  }
}

// ---------------------------------------------------------------------------
// Geometric Shapes (draw/geometric_shapes.zig)

std::array<Point, 3> cornerTrianglePoints(Corner corner, double fw, double fh) {
  switch (corner) {
    case Corner::TL:
      return {{{0, 0}, {0, fh}, {fw, 0}}};
    case Corner::TR:
      return {{{0, 0}, {fw, fh}, {fw, 0}}};
    case Corner::BL:
      return {{{0, 0}, {0, fh}, {fw, fh}}};
    case Corner::BR:
      return {{{0, fh}, {fw, fh}, {fw, 0}}};
  }
  return {};
}

void cornerTriangleShade(const Draw& d, Corner corner, uint8_t shade) {
  const auto p = cornerTrianglePoints(corner, d.m.cellWidth, d.m.cellHeight);
  d.c.triangle(p[0], p[1], p[2], shade);
}

void cornerTriangleOutline(const Draw& d, Corner corner) {
  const auto p = cornerTrianglePoints(corner, d.m.cellWidth, d.m.cellHeight);
  Path path = d.c.path();
  path.moveTo(p[0].x, p[0].y);
  path.lineTo(p[1].x, p[1].y);
  path.lineTo(p[2].x, p[2].y);
  path.close();
  d.c.innerStroke(path, {static_cast<double>(px(Thickness::Light, d.m.boxThickness))}, kOn);
}

void draw25E2_25E5(const Draw& d) {
  switch (d.cp) {
    case 0x25E2: return cornerTriangleShade(d, Corner::BR, kOn);
    case 0x25E3: return cornerTriangleShade(d, Corner::BL, kOn);
    case 0x25E4: return cornerTriangleShade(d, Corner::TL, kOn);
    case 0x25E5: return cornerTriangleShade(d, Corner::TR, kOn);
  }
}

void draw25F8_25FA(const Draw& d) {
  switch (d.cp) {
    case 0x25F8: return cornerTriangleOutline(d, Corner::TL);
    case 0x25F9: return cornerTriangleOutline(d, Corner::TR);
    case 0x25FA: return cornerTriangleOutline(d, Corner::BL);
  }
}

void draw25FF(const Draw& d) { cornerTriangleOutline(d, Corner::BR); }

// ---------------------------------------------------------------------------
// Powerline U+E0B0..U+E0D4 (draw/powerline.zig)

void drawE0B0(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  d.c.triangle({0, 0}, {w, h / 2}, {0, h}, kOn);
}

void drawE0B2(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  d.c.triangle({w, 0}, {0, h / 2}, {w, h}, kOn);
}

void drawE0B8(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  d.c.triangle({0, 0}, {w, h}, {0, h}, kOn);
}

void drawE0BA(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  d.c.triangle({w, 0}, {w, h}, {0, h}, kOn);
}

void drawE0BC(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  d.c.triangle({0, 0}, {w, 0}, {0, h}, kOn);
}

void drawE0BE(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  d.c.triangle({0, 0}, {w, 0}, {w, h}, kOn);
}

void drawE0B9(const Draw& d) { lightDiagonalUpperLeftToLowerRight(d); }
void drawE0BB(const Draw& d) { lightDiagonalUpperRightToLowerLeft(d); }
void drawE0BD(const Draw& d) { lightDiagonalUpperRightToLowerLeft(d); }
void drawE0BF(const Draw& d) { lightDiagonalUpperLeftToLowerRight(d); }

void drawE0B1(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  Path p = d.c.path();
  p.moveTo(0, 0);
  p.lineTo(w, h / 2);
  p.lineTo(0, h);
  d.c.stroke(p, {static_cast<double>(px(Thickness::Light, d.m.boxThickness))}, kOn);
}

void drawE0B3(const Draw& d) {
  drawE0B1(d);
  d.c.flipHorizontal();
}

constexpr double kArcCoefficient = (std::numbers::sqrt2 - 1.0) * 4.0 / 3.0;

void drawE0B4(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  const double c = kArcCoefficient;
  const double r = std::min(w, h / 2);
  Path p = d.c.path();
  p.moveTo(0, 0);
  p.curveTo(r * c, 0, r, r - r * c, r, r);
  p.lineTo(r, h - r);
  p.curveTo(r, h - r + r * c, r * c, h, 0, h);
  p.close();
  d.c.fill(p, kOn);
}

void drawE0B5(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  const double c = kArcCoefficient;
  const double r = std::min(w, h / 2);
  Path p = d.c.path();
  p.moveTo(0, 0);
  p.lineTo(1, 0);
  p.curveTo(r * c, 0, r, r - r * c, r, r);
  p.lineTo(r, h - r);
  p.curveTo(r, h - r + r * c, r * c, h, 1, h);
  p.lineTo(0, h);
  d.c.innerStroke(p, {static_cast<double>(d.m.boxThickness)}, kOn);
}

void drawE0B6(const Draw& d) {
  drawE0B4(d);
  d.c.flipHorizontal();
}

void drawE0B7(const Draw& d) {
  drawE0B5(d);
  d.c.flipHorizontal();
}

void drawE0D2(const Draw& d) {
  const double w = d.width;
  const double h = d.height;
  const double t = d.m.boxThickness;
  {
    Path p = d.c.path();
    p.moveTo(0, 0);
    p.lineTo(w, 0);
    p.lineTo(w / 2, h / 2 - t / 2);
    p.lineTo(0, h / 2 - t / 2);
    p.close();
    d.c.fill(p, kOn);
  }
  {
    Path p = d.c.path();
    p.moveTo(0, h);
    p.lineTo(w, h);
    p.lineTo(w / 2, h / 2 + t / 2);
    p.lineTo(0, h / 2 + t / 2);
    p.close();
    d.c.fill(p, kOn);
  }
}

void drawE0D4(const Draw& d) {
  drawE0D2(d);
  d.c.flipHorizontal();
}

// ---------------------------------------------------------------------------
// Branch Drawing U+F5D0..U+F60D (draw/branch.zig)

void fadingLine(const Draw& d, Edge4 to) {
  const CellMetrics& m = d.m;
  const int thick = px(Thickness::Light, m.boxThickness);
  const int hTop = sat(m.cellHeight, thick) / 2;
  const int hBottom = hTop + thick;
  const int vLeft = sat(m.cellWidth, thick) / 2;
  const int vRight = vLeft + thick;
  const double fw = m.cellWidth;
  const double fh = m.cellHeight;

  double color = (to == Edge4::Top || to == Edge4::Left) ? 0.0 : 255.0;
  const double inc = 255.0 / (to == Edge4::Top      ? fh
                              : to == Edge4::Bottom ? -fh
                              : to == Edge4::Left   ? fw
                                                    : -fw);
  if (to == Edge4::Top || to == Edge4::Bottom) {
    for (int y = 0; y < m.cellHeight; ++y) {
      for (int x = vLeft; x < vRight; ++x) d.c.pixel(x, y, static_cast<uint8_t>(std::round(color)));
      color += inc;
    }
  } else {
    for (int x = 0; x < m.cellWidth; ++x) {
      for (int y = hTop; y < hBottom; ++y) d.c.pixel(x, y, static_cast<uint8_t>(std::round(color)));
      color += inc;
    }
  }
}

enum BranchBits : uint8_t { kBranchUp = 1, kBranchRight = 2, kBranchDown = 4, kBranchLeft = 8, kBranchFilled = 16 };

void branchNode(const Draw& d, uint8_t node) {
  const CellMetrics& m = d.m;
  const int thick = px(Thickness::Light, m.boxThickness);
  const double fw = m.cellWidth;
  const double fh = m.cellHeight;
  const double ft = thick;
  const int hTop = sat(m.cellHeight, thick) / 2;
  const int hBottom = hTop + thick;
  const int vLeft = sat(m.cellWidth, thick) / 2;
  const int vRight = vLeft + thick;
  const double cx = vLeft + ft / 2;
  const double cy = hTop + ft / 2;
  const double r = std::min(std::min(cx, cy), std::min(fw - cx, fh - cy));

  if (node & kBranchUp) d.c.box(vLeft, 0, vRight, static_cast<int>(std::ceil(cy - r + ft / 2)), kOn);
  if (node & kBranchRight) d.c.box(static_cast<int>(std::floor(cx + r - ft / 2)), hTop, m.cellWidth, hBottom, kOn);
  if (node & kBranchDown) d.c.box(vLeft, static_cast<int>(std::floor(cy + r - ft / 2)), vRight, m.cellHeight, kOn);
  if (node & kBranchLeft) d.c.box(0, hTop, static_cast<int>(std::ceil(cx - r + ft / 2)), hBottom, kOn);

  Path p = d.c.path();
  if (node & kBranchFilled) {
    p.arc(cx, cy, r, 0, kPi * 2);
    p.close();
    d.c.fill(p, kOn);
  } else {
    p.arc(cx, cy, r - ft / 2, 0, kPi * 2);
    p.close();
    d.c.stroke(p, {ft}, kOn);
  }
}

void drawF5D0_F60D(const Draw& d) {
  constexpr Thickness kLight = Thickness::Light;
  switch (d.cp) {
    case 0xF5D0: return hlineMiddle(d, kLight);
    case 0xF5D1: return vlineMiddle(d, kLight);
    case 0xF5D2: return fadingLine(d, Edge4::Right);
    case 0xF5D3: return fadingLine(d, Edge4::Left);
    case 0xF5D4: return fadingLine(d, Edge4::Bottom);
    case 0xF5D5: return fadingLine(d, Edge4::Top);
    case 0xF5D6: return boxArc(d, Corner::BR, kLight);
    case 0xF5D7: return boxArc(d, Corner::BL, kLight);
    case 0xF5D8: return boxArc(d, Corner::TR, kLight);
    case 0xF5D9: return boxArc(d, Corner::TL, kLight);
    case 0xF5DA:
      vlineMiddle(d, kLight);
      return boxArc(d, Corner::TR, kLight);
    case 0xF5DB:
      vlineMiddle(d, kLight);
      return boxArc(d, Corner::BR, kLight);
    case 0xF5DC:
      boxArc(d, Corner::TR, kLight);
      return boxArc(d, Corner::BR, kLight);
    case 0xF5DD:
      vlineMiddle(d, kLight);
      return boxArc(d, Corner::TL, kLight);
    case 0xF5DE:
      vlineMiddle(d, kLight);
      return boxArc(d, Corner::BL, kLight);
    case 0xF5DF:
      boxArc(d, Corner::TL, kLight);
      return boxArc(d, Corner::BL, kLight);
    case 0xF5E0:
      boxArc(d, Corner::BL, kLight);
      return hlineMiddle(d, kLight);
    case 0xF5E1:
      boxArc(d, Corner::BR, kLight);
      return hlineMiddle(d, kLight);
    case 0xF5E2:
      boxArc(d, Corner::BR, kLight);
      return boxArc(d, Corner::BL, kLight);
    case 0xF5E3:
      boxArc(d, Corner::TL, kLight);
      return hlineMiddle(d, kLight);
    case 0xF5E4:
      boxArc(d, Corner::TR, kLight);
      return hlineMiddle(d, kLight);
    case 0xF5E5:
      boxArc(d, Corner::TR, kLight);
      return boxArc(d, Corner::TL, kLight);
    case 0xF5E6:
      vlineMiddle(d, kLight);
      boxArc(d, Corner::TL, kLight);
      return boxArc(d, Corner::TR, kLight);
    case 0xF5E7:
      vlineMiddle(d, kLight);
      boxArc(d, Corner::BL, kLight);
      return boxArc(d, Corner::BR, kLight);
    case 0xF5E8:
      hlineMiddle(d, kLight);
      boxArc(d, Corner::BL, kLight);
      return boxArc(d, Corner::TL, kLight);
    case 0xF5E9:
      hlineMiddle(d, kLight);
      boxArc(d, Corner::TR, kLight);
      return boxArc(d, Corner::BR, kLight);
    case 0xF5EA:
      vlineMiddle(d, kLight);
      boxArc(d, Corner::TL, kLight);
      return boxArc(d, Corner::BR, kLight);
    case 0xF5EB:
      vlineMiddle(d, kLight);
      boxArc(d, Corner::TR, kLight);
      return boxArc(d, Corner::BL, kLight);
    case 0xF5EC:
      hlineMiddle(d, kLight);
      boxArc(d, Corner::TL, kLight);
      return boxArc(d, Corner::BR, kLight);
    case 0xF5ED:
      hlineMiddle(d, kLight);
      boxArc(d, Corner::TR, kLight);
      return boxArc(d, Corner::BL, kLight);
  }
  // U+F5EE..U+F60D: filled and hollow nodes, in pairs.
  static constexpr uint8_t kNodes[16] = {
      0,
      kBranchRight,
      kBranchLeft,
      kBranchLeft | kBranchRight,
      kBranchDown,
      kBranchUp,
      kBranchUp | kBranchDown,
      kBranchRight | kBranchDown,
      kBranchLeft | kBranchDown,
      kBranchUp | kBranchRight,
      kBranchUp | kBranchLeft,
      kBranchUp | kBranchDown | kBranchRight,
      kBranchUp | kBranchDown | kBranchLeft,
      kBranchDown | kBranchLeft | kBranchRight,
      kBranchUp | kBranchLeft | kBranchRight,
      kBranchUp | kBranchDown | kBranchLeft | kBranchRight,
  };
  const uint32_t index = d.cp - 0xF5EE;
  branchNode(d, kNodes[index / 2] | (index % 2 == 0 ? kBranchFilled : 0));
}

// ---------------------------------------------------------------------------
// Symbols for Legacy Computing U+1FB00..U+1FBEF
// (draw/symbols_for_legacy_computing.zig)

void draw1FB00_1FB3B(const Draw& d) {
  const uint32_t idx = d.cp - 0x1FB00;
  const uint32_t bits = idx + idx / 0x14 + 1;
  if (bits & 1) fillFrac(d, 0, kHalf, 0, kThird);
  if (bits & 2) fillFrac(d, kHalf, 1, 0, kThird);
  if (bits & 4) fillFrac(d, 0, kHalf, kThird, kTwoThirds);
  if (bits & 8) fillFrac(d, kHalf, 1, kThird, kTwoThirds);
  if (bits & 16) fillFrac(d, 0, kHalf, kTwoThirds, 1);
  if (bits & 32) fillFrac(d, kHalf, 1, kTwoThirds, 1);
}

// 4 rows of 3 columns, '#' filled.
constexpr const char* kSmoothMosaics[] = {
    "......#..##.",  // U+1FB3C
    "......#..###",  // U+1FB3D
    "...#..#..##.",  // U+1FB3E
    "...#..##.###",  // U+1FB3F
    "#..#..##.##.",  // U+1FB40
    ".###########",  // U+1FB41
    "..##########",  // U+1FB42
    ".##.########",  // U+1FB43
    "..#.########",  // U+1FB44
    ".##.##.#####",  // U+1FB45
    ".....#######",  // U+1FB46
    "........#.##",  // U+1FB47
    "........####",  // U+1FB48
    ".....#..#.##",  // U+1FB49
    ".....#.#####",  // U+1FB4A
    "..#..#.##.##",  // U+1FB4B
    "##.#########",  // U+1FB4C
    "#..#########",  // U+1FB4D
    "##.##.######",  // U+1FB4E
    "#..##.######",  // U+1FB4F
    "##.##.##.###",  // U+1FB50
    "...#..######",  // U+1FB51
    "#########.##",  // U+1FB52
    "#########..#",  // U+1FB53
    "######.##.##",  // U+1FB54
    "######.##..#",  // U+1FB55
    "###.##.##.##",  // U+1FB56
    "##.#........",  // U+1FB57
    "####........",  // U+1FB58
    "##.#..#.....",  // U+1FB59
    "#####.#.....",  // U+1FB5A
    "##.##.#..#..",  // U+1FB5B
    "#######.....",  // U+1FB5C
    "###########.",  // U+1FB5D
    "##########..",  // U+1FB5E
    "########.##.",  // U+1FB5F
    "########.#..",  // U+1FB60
    "#####.##.##.",  // U+1FB61
    ".##..#......",  // U+1FB62
    "###..#......",  // U+1FB63
    ".##..#..#...",  // U+1FB64
    "###.##..#...",  // U+1FB65
    ".##.##..#..#",  // U+1FB66
    "######..#...",  // U+1FB67
};

void draw1FB3C_1FB67(const Draw& d) {
  const char* p = kSmoothMosaics[d.cp - 0x1FB3C];
  const auto on = [p](int row, int col) { return p[row * 3 + col] == '#'; };
  const double top = 0.0;
  const double upper = kThird * d.m.cellHeight;
  const double lower = kTwoThirds * d.m.cellHeight;
  const double bottom = d.m.cellHeight;
  const double left = 0.0;
  const double center = kHalf * d.m.cellWidth;
  const double right = d.m.cellWidth;

  Path path = d.c.path();
  if (on(0, 0)) path.lineTo(left, top);
  if (on(1, 0) && (!on(0, 0) || !on(2, 0))) path.lineTo(left, upper);
  if (on(2, 0) && (!on(1, 0) || !on(3, 0))) path.lineTo(left, lower);
  if (on(3, 0)) path.lineTo(left, bottom);
  if (on(3, 1) && (!on(3, 0) || !on(3, 2))) path.lineTo(center, bottom);
  if (on(3, 2)) path.lineTo(right, bottom);
  if (on(2, 2) && (!on(3, 2) || !on(1, 2))) path.lineTo(right, lower);
  if (on(1, 2) && (!on(2, 2) || !on(0, 2))) path.lineTo(right, upper);
  if (on(0, 2)) path.lineTo(right, top);
  if (on(0, 1) && (!on(0, 2) || !on(0, 0))) path.lineTo(center, top);
  path.close();
  d.c.fill(path, kOn);
}

void edgeTriangle(const Draw& d, Edge4 edge) {
  const double upper = 0.0;
  const double middle = std::round(d.m.cellHeight / 2.0);
  const double lower = d.m.cellHeight;
  const double left = 0.0;
  const double center = std::round(d.m.cellWidth / 2.0);
  const double right = d.m.cellWidth;
  Point a{};
  Point b{};
  switch (edge) {
    case Edge4::Top:
      a = {right, upper};
      b = {left, upper};
      break;
    case Edge4::Left:
      a = {left, upper};
      b = {left, lower};
      break;
    case Edge4::Bottom:
      a = {left, lower};
      b = {right, lower};
      break;
    case Edge4::Right:
      a = {right, lower};
      b = {right, upper};
      break;
  }
  d.c.triangle({center, middle}, a, b, kOn);
}

void draw1FB68_1FB6F(const Draw& d) {
  static constexpr Edge4 kEdges[4] = {Edge4::Left, Edge4::Top, Edge4::Right, Edge4::Bottom};
  const uint32_t idx = d.cp - 0x1FB68;
  edgeTriangle(d, kEdges[idx % 4]);
  if (idx < 4) {
    d.c.invert();
    d.c.clipToCell();
  }
}

void draw1FB70_1FB75(const Draw& d) {
  const int n = static_cast<int>(d.cp + 1 - 0x1FB70);
  fillFrac(d, n / 8.0, (n + 1) / 8.0, 0, 1);
}

void draw1FB76_1FB7B(const Draw& d) {
  const int n = static_cast<int>(d.cp + 1 - 0x1FB76);
  fillFrac(d, 0, 1, n / 8.0, (n + 1) / 8.0);
}

void checkerboardFill(const Draw& d, int parity) {
  const int cw = d.m.cellWidth;
  const int ch = d.m.cellHeight;
  const int xSize = 4;
  const int ySize = static_cast<int>(std::round(4 * (static_cast<double>(ch) / cw)));
  for (int x = 0; x < xSize; ++x) {
    const int x0 = cw * x / xSize;
    const int x1 = cw * (x + 1) / xSize;
    for (int y = 0; y < ySize; ++y) {
      const int y0 = ch * y / ySize;
      const int y1 = ch * (y + 1) / ySize;
      if ((x + y) % 2 == parity) d.c.rect(x0, y0, sat(x1, x0), sat(y1, y0), kOn);
    }
  }
}

void draw1FB7C_1FB97(const Draw& d) {
  switch (d.cp) {
    case 0x1FB7C:
      block(d, kLeft, kEighth, 1);
      return block(d, kLower, 1, kEighth);
    case 0x1FB7D:
      block(d, kLeft, kEighth, 1);
      return block(d, kUpper, 1, kEighth);
    case 0x1FB7E:
      block(d, kRight, kEighth, 1);
      return block(d, kUpper, 1, kEighth);
    case 0x1FB7F:
      block(d, kRight, kEighth, 1);
      return block(d, kLower, 1, kEighth);
    case 0x1FB80:
      block(d, kUpper, 1, kEighth);
      return block(d, kLower, 1, kEighth);
    case 0x1FB81:
      for (const int n : {0, 2, 4, 7}) fillFrac(d, 0, 1, n / 8.0, (n + 1) / 8.0);
      return;
    case 0x1FB82: return block(d, kUpper, 1, kQuarter);
    case 0x1FB83: return block(d, kUpper, 1, kThreeEighths);
    case 0x1FB84: return block(d, kUpper, 1, kFiveEighths);
    case 0x1FB85: return block(d, kUpper, 1, kThreeQuarters);
    case 0x1FB86: return block(d, kUpper, 1, kSevenEighths);
    case 0x1FB87: return block(d, kRight, kQuarter, 1);
    case 0x1FB88: return block(d, kRight, kThreeEighths, 1);
    case 0x1FB89: return block(d, kRight, kFiveEighths, 1);
    case 0x1FB8A: return block(d, kRight, kThreeQuarters, 1);
    case 0x1FB8B: return block(d, kRight, kSevenEighths, 1);
    case 0x1FB8C: return blockShade(d, kLeft, kHalf, 1, kShadeMedium);
    case 0x1FB8D: return blockShade(d, kRight, kHalf, 1, kShadeMedium);
    case 0x1FB8E: return blockShade(d, kUpper, 1, kHalf, kShadeMedium);
    case 0x1FB8F: return blockShade(d, kLower, 1, kHalf, kShadeMedium);
    case 0x1FB90: return fullBlockShade(d, kShadeMedium);
    case 0x1FB91:
      fullBlockShade(d, kShadeMedium);
      return block(d, kUpper, 1, kHalf);
    case 0x1FB92:
      fullBlockShade(d, kShadeMedium);
      return block(d, kLower, 1, kHalf);
    case 0x1FB93:
      return;
    case 0x1FB94:
      fullBlockShade(d, kShadeMedium);
      return block(d, kRight, kHalf, 1);
    case 0x1FB95: return checkerboardFill(d, 0);
    case 0x1FB96: return checkerboardFill(d, 1);
    case 0x1FB97:
      d.c.box(0, d.height / 4, d.width, 2 * d.height / 4, kOn);
      d.c.box(0, 3 * d.height / 4, d.width, d.height, kOn);
      return;
  }
}

void diagonalFill(const Draw& d, bool upperLeft) {
  d.c.clipToCell();
  const int thick = px(Thickness::Light, d.m.boxThickness);
  const int lineCount = d.m.cellWidth / (2 * thick);
  if (lineCount == 0) return;
  const double fw = d.m.cellWidth;
  const double fh = d.m.cellHeight;
  const double stride = std::round(fw / lineCount);
  for (int i = -lineCount; i <= lineCount; ++i) {
    const double x = i * stride;
    if (upperLeft) {
      d.c.line({x, 0}, {fw + x, fh}, thick);
    } else {
      d.c.line({fw + x, 0}, {x, fh}, thick);
    }
  }
}

void draw1FB98(const Draw& d) { diagonalFill(d, true); }
void draw1FB99(const Draw& d) { diagonalFill(d, false); }

void draw1FB9A_1FB9F(const Draw& d) {
  switch (d.cp) {
    case 0x1FB9A:
      edgeTriangle(d, Edge4::Top);
      return edgeTriangle(d, Edge4::Bottom);
    case 0x1FB9B:
      edgeTriangle(d, Edge4::Left);
      return edgeTriangle(d, Edge4::Right);
    case 0x1FB9C: return cornerTriangleShade(d, Corner::TL, kShadeMedium);
    case 0x1FB9D: return cornerTriangleShade(d, Corner::TR, kShadeMedium);
    case 0x1FB9E: return cornerTriangleShade(d, Corner::BR, kShadeMedium);
    case 0x1FB9F: return cornerTriangleShade(d, Corner::BL, kShadeMedium);
  }
}

enum QuadBits : uint8_t { kTL = 1, kTR = 2, kBL = 4, kBR = 8 };

void cornerDiagonalLines(const Draw& d, uint8_t corners) {
  const double fw = d.m.cellWidth;
  const double fh = d.m.cellHeight;
  const double thick = px(Thickness::Light, d.m.boxThickness);
  const double cx = d.m.cellWidth / 2 + d.m.cellWidth % 2;
  const double cy = d.m.cellHeight / 2 + d.m.cellHeight % 2;
  if (corners & kTL) d.c.line({cx, 0}, {0, cy}, thick);
  if (corners & kTR) d.c.line({cx, 0}, {fw, cy}, thick);
  if (corners & kBL) d.c.line({cx, fh}, {0, cy}, thick);
  if (corners & kBR) d.c.line({cx, fh}, {fw, cy}, thick);
}

void draw1FBA0_1FBAE(const Draw& d) {
  static constexpr uint8_t kCorners[15] = {
      kTL,       kTR,       kBL,       kBR,             kTL | kBL,       kTR | kBR,       kBL | kBR,
      kTL | kTR, kTL | kBR, kTR | kBL, kTR | kBL | kBR, kTL | kBL | kBR, kTL | kTR | kBR, kTL | kTR | kBL,
      kTL | kTR | kBL | kBR,
  };
  cornerDiagonalLines(d, kCorners[d.cp - 0x1FBA0]);
}

void draw1FBAF(const Draw& d) {
  linesChar(d, {Stroke::Heavy, Stroke::Light, Stroke::Heavy, Stroke::Light});
}

void draw1FBBD(const Draw& d) {
  lightDiagonalCross(d);
  d.c.invert();
  d.c.clipToCell();
}

void draw1FBBE(const Draw& d) {
  cornerDiagonalLines(d, kBR);
  d.c.invert();
  d.c.clipToCell();
}

void draw1FBBF(const Draw& d) {
  cornerDiagonalLines(d, kTL | kTR | kBL | kBR);
  d.c.invert();
  d.c.clipToCell();
}

void draw1FBCE(const Draw& d) { block(d, kLeft, kTwoThirds, 1); }
void draw1FBCF(const Draw& d) { block(d, kLeft, kThird, 1); }

void cellDiagonal(const Draw& d, Align from, Align to) {
  const double fw = d.m.cellWidth;
  const double fh = d.m.cellHeight;
  d.c.line({alignX(from.h, fw), alignY(from.v, fh)}, {alignX(to.h, fw), alignY(to.v, fh)},
           px(Thickness::Light, d.m.boxThickness));
}

void draw1FBD0_1FBDF(const Draw& d) {
  switch (d.cp) {
    case 0x1FBD0: return cellDiagonal(d, kRight, kLowerLeft);
    case 0x1FBD1: return cellDiagonal(d, kUpperRight, kLeft);
    case 0x1FBD2: return cellDiagonal(d, kUpperLeft, kRight);
    case 0x1FBD3: return cellDiagonal(d, kLeft, kLowerRight);
    case 0x1FBD4: return cellDiagonal(d, kUpperLeft, kLower);
    case 0x1FBD5: return cellDiagonal(d, kUpper, kLowerRight);
    case 0x1FBD6: return cellDiagonal(d, kUpperRight, kLower);
    case 0x1FBD7: return cellDiagonal(d, kUpper, kLowerLeft);
    case 0x1FBD8:
      cellDiagonal(d, kUpperLeft, kCenter);
      return cellDiagonal(d, kCenter, kUpperRight);
    case 0x1FBD9:
      cellDiagonal(d, kUpperRight, kCenter);
      return cellDiagonal(d, kCenter, kLowerRight);
    case 0x1FBDA:
      cellDiagonal(d, kLowerLeft, kCenter);
      return cellDiagonal(d, kCenter, kLowerRight);
    case 0x1FBDB:
      cellDiagonal(d, kUpperLeft, kCenter);
      return cellDiagonal(d, kCenter, kLowerLeft);
    case 0x1FBDC:
      cellDiagonal(d, kUpperLeft, kLower);
      return cellDiagonal(d, kLower, kUpperRight);
    case 0x1FBDD:
      cellDiagonal(d, kUpperRight, kLeft);
      return cellDiagonal(d, kLeft, kLowerRight);
    case 0x1FBDE:
      cellDiagonal(d, kLowerLeft, kUpper);
      return cellDiagonal(d, kUpper, kLowerRight);
    case 0x1FBDF:
      cellDiagonal(d, kUpperLeft, kRight);
      return cellDiagonal(d, kRight, kLowerLeft);
  }
}

void legacyCircle(const Draw& d, Align position, bool filled) {
  d.c.clipToCell();
  const double fw = d.m.cellWidth;
  const double fh = d.m.cellHeight;
  const double x = alignX(position.h, fw);
  const double y = alignY(position.v, fh);
  const double r = 0.5 * std::min(fw, fh);
  const double lineWidth = px(Thickness::Light, d.m.boxThickness);
  Path p = d.c.path();
  if (filled) {
    p.arc(x, y, r, 0, kPi * 2);
    p.close();
    d.c.fill(p, kOn);
  } else {
    p.arc(x, y, r - lineWidth / 2, 0, kPi * 2);
    p.close();
    d.c.stroke(p, {lineWidth}, kOn);
  }
}

void draw1FBE0_1FBEF(const Draw& d) {
  switch (d.cp) {
    case 0x1FBE0: return legacyCircle(d, kUpper, false);
    case 0x1FBE1: return legacyCircle(d, kRight, false);
    case 0x1FBE2: return legacyCircle(d, kLower, false);
    case 0x1FBE3: return legacyCircle(d, kLeft, false);
    case 0x1FBE4: return block(d, kUpper, 0.5, 0.5);
    case 0x1FBE5: return block(d, kLower, 0.5, 0.5);
    case 0x1FBE6: return block(d, kLeft, 0.5, 0.5);
    case 0x1FBE7: return block(d, kRight, 0.5, 0.5);
    case 0x1FBE8: return legacyCircle(d, kUpper, true);
    case 0x1FBE9: return legacyCircle(d, kRight, true);
    case 0x1FBEA: return legacyCircle(d, kLower, true);
    case 0x1FBEB: return legacyCircle(d, kLeft, true);
    case 0x1FBEC: return legacyCircle(d, kUpperRight, true);
    case 0x1FBED: return legacyCircle(d, kLowerLeft, true);
    case 0x1FBEE: return legacyCircle(d, kLowerRight, true);
    case 0x1FBEF: return legacyCircle(d, kUpperLeft, true);
  }
}

// ---------------------------------------------------------------------------
// Symbols for Legacy Computing Supplement U+1CC00..U+1CEBF
// (draw/symbols_for_legacy_computing_supplement.zig)

// Bit n - 1 set for octant n, from draw/octants.txt.
constexpr std::array<uint8_t, 230> kOctants = {
    0x04, 0x06, 0x07, 0x08, 0x09, 0x0B, 0x0C, 0x0D, 0x0E, 0x10, 0x11, 0x12, 0x13, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
    0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38,
    0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A,
    0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x51, 0x52, 0x53, 0x54, 0x56, 0x57, 0x58, 0x59, 0x5B, 0x5C, 0x5D,
    0x5E, 0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6E,
    0x6F, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x7B, 0x7C, 0x7D, 0x7E,
    0x7F, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F,
    0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0x9B, 0x9C, 0x9D, 0x9E, 0x9F,
    0xA1, 0xA2, 0xA3, 0xA4, 0xA6, 0xA7, 0xA8, 0xA9, 0xAB, 0xAC, 0xAD, 0xAE, 0xB0, 0xB1, 0xB2, 0xB3,
    0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF, 0xC1, 0xC2, 0xC3, 0xC4,
    0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xCB, 0xCC, 0xCD, 0xCE, 0xCF, 0xD0, 0xD1, 0xD2, 0xD3, 0xD4,
    0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xDB, 0xDC, 0xDD, 0xDE, 0xDF, 0xE0, 0xE1, 0xE2, 0xE3, 0xE4,
    0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xEB, 0xEC, 0xED, 0xEE, 0xEF, 0xF1, 0xF2, 0xF3, 0xF4, 0xF6,
    0xF7, 0xF8, 0xF9, 0xFB, 0xFD, 0xFE,
};

void draw1CD00_1CDE5(const Draw& d) {
  const uint8_t oct = kOctants[d.cp - 0x1CD00];
  for (int i = 0; i < 8; ++i) {
    if ((oct >> i) & 1) {
      const double x0 = (i % 2) * kHalf;
      const double y0 = (i / 2) * kQuarter;
      fillFrac(d, x0, x0 + kHalf, y0, y0 + kQuarter);
    }
  }
}

void draw1CC21_1CC2F(const Draw& d) {
  const uint32_t quad = (d.cp - 0x1CC20) & 0xF;
  const int width = d.width;
  const int height = d.height;
  const int gap = std::max(1, width / 12);
  const int midGapX = gap * 2 + width % 2;
  const int midGapY = gap * 2 + height % 2;
  const int w = (width - gap * 2 - midGapX) / 2;
  const int h = (height - gap * 2 - midGapY) / 2;
  if (quad & kTL) d.c.box(gap, gap, gap + w, gap + h, kOn);
  if (quad & kTR) d.c.box(gap + w + midGapX, gap, gap + w + midGapX + w, gap + h, kOn);
  if (quad & kBL) d.c.box(gap, gap + h + midGapY, gap + w, gap + h + midGapY + h, kOn);
  if (quad & kBR) d.c.box(gap + w + midGapX, gap + h + midGapY, gap + w + midGapX + w, gap + h + midGapY + h, kOn);
}

// Quarter of an ellipse (x, y, w, h in cells of the enclosing figure) whose
// piece in this cell is drawn.
void circlePiece(const Draw& d, double x, double y, double w, double h, Corner corner) {
  const double wdth = d.width * w;
  const double hght = d.height * h;
  const double xp = d.width * x;
  const double yp = d.height * y;
  d.c.clipToCell();
  const double cw = kArcCoefficient * wdth;
  const double ch = kArcCoefficient * hght;
  const double thick = d.m.boxThickness;
  const double ht = thick * 0.5;

  Path p = d.c.path();
  switch (corner) {
    case Corner::TL:
      p.moveTo(wdth - xp, ht - yp);
      p.curveTo(wdth - cw - xp, ht - yp, ht - xp, hght - ch - yp, ht - xp, hght - yp);
      break;
    case Corner::TR:
      p.moveTo(wdth - xp, ht - yp);
      p.curveTo(wdth + cw - xp, ht - yp, wdth * 2 - ht - xp, hght - ch - yp, wdth * 2 - ht - xp, hght - yp);
      break;
    case Corner::BL:
      p.moveTo(ht - xp, hght - yp);
      p.curveTo(ht - xp, hght + ch - yp, wdth - cw - xp, hght * 2 - ht - yp, wdth - xp, hght * 2 - ht - yp);
      break;
    case Corner::BR:
      p.moveTo(wdth * 2 - ht - xp, hght - yp);
      p.curveTo(wdth * 2 - ht - xp, hght + ch - yp, wdth + cw - xp, hght * 2 - ht - yp, wdth - xp,
                hght * 2 - ht - yp);
      break;
  }
  d.c.stroke(p, {thick}, kOn);
}

void draw1CC30_1CC3F(const Draw& d) {
  switch (d.cp) {
    case 0x1CC30: return circlePiece(d, 0, 0, 2, 2, Corner::TL);
    case 0x1CC31: return circlePiece(d, 1, 0, 2, 2, Corner::TL);
    case 0x1CC32: return circlePiece(d, 2, 0, 2, 2, Corner::TR);
    case 0x1CC33: return circlePiece(d, 3, 0, 2, 2, Corner::TR);
    case 0x1CC34: return circlePiece(d, 0, 1, 2, 2, Corner::TL);
    case 0x1CC35: return circlePiece(d, 0, 0, 1, 1, Corner::TL);
    case 0x1CC36: return circlePiece(d, 1, 0, 1, 1, Corner::TR);
    case 0x1CC37: return circlePiece(d, 3, 1, 2, 2, Corner::TR);
    case 0x1CC38: return circlePiece(d, 0, 2, 2, 2, Corner::BL);
    case 0x1CC39: return circlePiece(d, 0, 1, 1, 1, Corner::BL);
    case 0x1CC3A: return circlePiece(d, 1, 1, 1, 1, Corner::BR);
    case 0x1CC3B: return circlePiece(d, 3, 2, 2, 2, Corner::BR);
    case 0x1CC3C: return circlePiece(d, 0, 3, 2, 2, Corner::BL);
    case 0x1CC3D: return circlePiece(d, 1, 3, 2, 2, Corner::BL);
    case 0x1CC3E: return circlePiece(d, 2, 3, 2, 2, Corner::BR);
    case 0x1CC3F: return circlePiece(d, 3, 3, 2, 2, Corner::BR);
  }
}

void draw1CC1B_1CC1E(const Draw& d) {
  const int w = d.width;
  const int h = d.height;
  const int t = d.m.boxThickness;
  switch (d.cp) {
    case 0x1CC1B:
      linesChar(d, {.right = Stroke::Light, .left = Stroke::Light});
      return d.c.box(w - t, 0, w, h / 2, kOn);
    case 0x1CC1C:
      linesChar(d, {.right = Stroke::Light, .left = Stroke::Light});
      return d.c.box(w - t, h / 2, w, h, kOn);
    case 0x1CC1D:
      d.c.box(0, 0, w, t, kOn);
      return d.c.box(0, 0, t, h / 2, kOn);
    case 0x1CC1E:
      d.c.box(0, h - t, w, h, kOn);
      return d.c.box(0, h / 2, t, h, kOn);
  }
}

void draw1CE00(const Draw& d) {
  legacyCircle(d, kLeft, false);
  legacyCircle(d, kRight, false);
}

void draw1CE01(const Draw& d) {
  legacyCircle(d, kUpper, false);
  legacyCircle(d, kLower, false);
}

void draw1CE0B(const Draw& d) {
  circlePiece(d, 0, 0, 1, 0.5, Corner::TL);
  circlePiece(d, 0, 0, 1, 0.5, Corner::BL);
}

void draw1CE0C(const Draw& d) {
  circlePiece(d, 1, 0, 1, 0.5, Corner::TR);
  circlePiece(d, 1, 0, 1, 0.5, Corner::BR);
}

void draw1CE16_1CE19(const Draw& d) {
  const int w = d.width;
  const int h = d.height;
  const int t = d.m.boxThickness;
  linesChar(d, {.up = Stroke::Light, .down = Stroke::Light});
  switch (d.cp) {
    case 0x1CE16: return d.c.box(w / 2, 0, w, t, kOn);
    case 0x1CE17: return d.c.box(w / 2, h - t, w, h, kOn);
    case 0x1CE18: return d.c.box(0, 0, w / 2, t, kOn);
    case 0x1CE19: return d.c.box(0, h - t, w / 2, h, kOn);
  }
}

void draw1CE51_1CE8F(const Draw& d) {
  const uint32_t sex = (d.cp - 0x1CE50) & 0x3F;
  const int width = d.width;
  const int height = d.height;
  const int gap = std::max(1, width / 12);
  const int midGapX = gap * 2 + width % 2;
  const int midGapY = gap * 2 + (height % 3) / 2;
  const int w = (width - gap * 2 - midGapX) / 2;
  const int hRaw = height - gap * 2 - midGapY * 2;
  const int h = hRaw >= 0 ? hRaw / 3 : -((-hRaw + 2) / 3);
  const int hMid = height - gap * 2 - midGapY * 2 - h * 2;
  const int xr = gap + w + midGapX;
  const int ym = gap + h + midGapY;
  const int yb = ym + hMid + midGapY;
  if (sex & 1) d.c.box(gap, gap, gap + w, gap + h, kOn);
  if (sex & 2) d.c.box(xr, gap, xr + w, gap + h, kOn);
  if (sex & 4) d.c.box(gap, ym, gap + w, ym + hMid, kOn);
  if (sex & 8) d.c.box(xr, ym, xr + w, ym + hMid, kOn);
  if (sex & 16) d.c.box(gap, yb, gap + w, yb + h, kOn);
  if (sex & 32) d.c.box(xr, yb, xr + w, yb + h, kOn);
}

void draw1CE90_1CEAF(const Draw& d) {
  if (d.cp <= 0x1CE9F) {
    const uint32_t i = d.cp - 0x1CE90;
    const double x0 = (i % 4) * kQuarter;
    const double y0 = (i / 4) * kQuarter;
    fillFrac(d, x0, x0 + kQuarter, y0, y0 + kQuarter);
    return;
  }
  // x0, x1, y0, y1 in quarters.
  static constexpr uint8_t kRects[16][4] = {
      {2, 4, 3, 4}, {1, 4, 3, 4}, {0, 3, 3, 4}, {0, 2, 3, 4}, {0, 1, 2, 4}, {0, 1, 1, 4},
      {0, 1, 0, 3}, {0, 1, 0, 2}, {0, 2, 0, 1}, {0, 3, 0, 1}, {1, 4, 0, 1}, {2, 4, 0, 1},
      {3, 4, 0, 2}, {3, 4, 0, 3}, {3, 4, 1, 4}, {3, 4, 2, 4},
  };
  const uint8_t* r = kRects[d.cp - 0x1CEA0];
  fillFrac(d, r[0] * kQuarter, r[1] * kQuarter, r[2] * kQuarter, r[3] * kQuarter);
}

// ---------------------------------------------------------------------------
// Decorations and cursors (draw/special.zig)

void underlineSingle(const Draw& d) {
  const int y = std::min(d.m.underlinePosition, sat(d.height + d.c.padY(), d.m.underlineThickness));
  d.c.rect(0, y, d.width, d.m.underlineThickness, kOn);
}

void underlineDouble(const Draw& d) {
  const int t = d.m.underlineThickness;
  const int y = std::min(d.m.underlinePosition, sat(d.height + d.c.padY(), 2 * t));
  d.c.rect(0, sat(y, t), d.width, t, kOn);
  d.c.rect(0, y + t, d.width, t, kOn);
}

void underlineDotted(const Draw& d) {
  const double fw = d.width;
  const double fh = d.height;
  const double pos = d.m.underlinePosition;
  const double thick = d.m.underlineThickness;
  const double radius = std::numbers::sqrt2 / 2 * thick;
  const double y = std::min(pos + 0.5 * thick, fh + d.c.padY() - std::ceil(radius));
  const double dotCount = std::max(
      std::min({std::ceil(fw / (4 * radius)), std::floor(fw / (3 * radius)), std::floor(fw / (2 * radius + 1))}),
      1.0);
  Path p = d.c.path();
  double x = (fw / dotCount) / 2;
  for (int i = 0; i < static_cast<int>(dotCount); ++i) {
    p.arc(x, y, radius, 0.0, 2 * kPi);
    p.close();
    x += fw / dotCount;
  }
  d.c.fill(p, kOn);
}

void underlineDashed(const Draw& d) {
  const int y = std::min(d.m.underlinePosition, sat(d.height + d.c.padY(), d.m.underlineThickness));
  const int dashWidth = d.width / 3 + 1;
  const int dashCount = d.width / dashWidth + 1;
  for (int i = 0; i < dashCount; i += 2) d.c.rect(i * dashWidth, y, dashWidth, d.m.underlineThickness, kOn);
}

void underlineCurly(const Draw& d) {
  const double fw = d.width;
  const double fh = d.height;
  const double pos = d.m.underlinePosition;
  const double lineWidth = d.m.underlineThickness;
  const double amplitude = fw / kPi;
  const double top = std::min(pos, fh + d.c.padY() - amplitude - lineWidth);
  const double bottom = top + amplitude;
  const double r = 0.4;
  const double center = 0.5 * fw;
  Path p = d.c.path();
  p.moveTo(0, bottom);
  p.curveTo(center * r, bottom, center - center * r, top, center, top);
  p.curveTo(center + center * r, top, fw - center * r, bottom, fw, bottom);
  d.c.stroke(p, {lineWidth, Cap::Round}, kOn);
}

void strikethrough(const Draw& d) {
  d.c.rect(0, d.m.strikethroughPosition, d.width, d.m.strikethroughThickness, kOn);
}

void overline(const Draw& d) {
  const int y = std::max(d.m.overlinePosition, -d.c.padY());
  d.c.rect(0, y, d.width, d.m.overlineThickness, kOn);
}

void cursorBlock(const Draw& d) { d.c.rect(0, 0, d.width, d.height, kOn); }

void cursorHollow(const Draw& d) {
  const int t = d.m.cursorThickness;
  d.c.rect(0, 0, d.width, d.height, kOn);
  d.c.rect(t, t, sat(d.width, t * 2), sat(d.height, t * 2), kOff);
}

void cursorBar(const Draw& d) {
  const int t = d.m.cursorThickness;
  d.c.rect(-((t + 1) / 2), 0, t, d.height, kOn);
}

void cursorUnderline(const Draw& d) {
  const int y = std::min(d.m.underlinePosition, sat(d.height + d.c.padY(), d.m.underlineThickness));
  d.c.rect(0, y, d.width, d.m.cursorThickness, kOn);
}

// Ghostty draws the lock cursor with U+F023 (Font Awesome lock) from its
// embedded Symbols Nerd Font, constrained as fit_cover1 / icon height /
// center1. The outline is that glyph's, in font units (y up).
enum class LockOp : uint8_t { Move, Line, Quad, Close };

struct LockStep {
  LockOp op;
  double x1 = 0;
  double y1 = 0;
  double x2 = 0;
  double y2 = 0;
};

constexpr LockStep kLockOutline[] = {
    {LockOp::Move, 532, 1028},
    {LockOp::Line, 532, 850},
    {LockOp::Line, 1122, 850},
    {LockOp::Line, 1122, 1028},
    {LockOp::Quad, 1122, 1150, 1035.5, 1236.5},
    {LockOp::Quad, 949, 1323, 827, 1323},
    {LockOp::Quad, 705, 1323, 618.5, 1236.5},
    {LockOp::Quad, 532, 1150, 532, 1028},
    {LockOp::Close},
    {LockOp::Move, 295, 850},
    {LockOp::Line, 295, 1028},
    {LockOp::Quad, 295, 1173, 366, 1295},
    {LockOp::Quad, 437, 1417, 559.5, 1488},
    {LockOp::Quad, 682, 1559, 827, 1559},
    {LockOp::Quad, 972, 1559, 1094.5, 1488},
    {LockOp::Quad, 1217, 1417, 1288, 1295},
    {LockOp::Quad, 1359, 1173, 1359, 1028},
    {LockOp::Line, 1359, 850},
    {LockOp::Line, 1418, 850},
    {LockOp::Quad, 1516, 850, 1585, 781},
    {LockOp::Quad, 1654, 712, 1654, 614},
    {LockOp::Line, 1654, -95},
    {LockOp::Quad, 1654, -192, 1585, -261.5},
    {LockOp::Quad, 1516, -331, 1418, -331},
    {LockOp::Line, 236, -331},
    {LockOp::Quad, 138, -331, 69, -261.5},
    {LockOp::Quad, 0, -192, 0, -95},
    {LockOp::Line, 0, 614},
    {LockOp::Quad, 0, 712, 69, 781},
    {LockOp::Quad, 138, 850, 236, 850},
    {LockOp::Close},
};

constexpr double kLockWidth = 1654;
constexpr double kLockBottom = -331;
constexpr double kLockTop = 1559;

void cursorLock(const Draw& d) {
  const double faceWidth = d.m.cellWidth;
  const double faceHeight = d.m.cellHeight;
  const double iconHeight = (2.0 * d.m.capHeight + faceHeight) / 3.0;
  const double scale = std::min(faceWidth / kLockWidth, iconHeight / (kLockTop - kLockBottom));
  const double x0 = std::max(0.0, (faceWidth - kLockWidth * scale) / 2);
  const double y0 = (faceHeight - (kLockTop - kLockBottom) * scale) / 2;
  const auto map = [&](double u, double v) { return Point{x0 + u * scale, y0 + (kLockTop - v) * scale}; };

  Path p = d.c.path();
  Point current{};
  for (const LockStep& s : kLockOutline) {
    switch (s.op) {
      case LockOp::Move:
        current = map(s.x1, s.y1);
        p.moveTo(current.x, current.y);
        break;
      case LockOp::Line:
        current = map(s.x1, s.y1);
        p.lineTo(current.x, current.y);
        break;
      case LockOp::Quad: {
        const Point q = map(s.x1, s.y1);
        const Point e = map(s.x2, s.y2);
        p.curveTo(current.x + 2.0 / 3.0 * (q.x - current.x), current.y + 2.0 / 3.0 * (q.y - current.y),
                  e.x + 2.0 / 3.0 * (q.x - e.x), e.y + 2.0 / 3.0 * (q.y - e.y), e.x, e.y);
        current = e;
        break;
      }
      case LockOp::Close:
        p.close();
        break;
    }
  }
  // A font rasterizer's coverage rather than z2d's 4x4 samples.
  d.c.fill(p, kOn, 16);
}

// ---------------------------------------------------------------------------
// Dispatch

using DrawFn = void (*)(const Draw&);

struct Range {
  uint32_t min;
  uint32_t max;
  DrawFn draw;
};

constexpr Range kRanges[] = {
    {0x2500, 0x257F, draw2500_257F},     {0x2580, 0x259F, draw2580_259F},     {0x25E2, 0x25E5, draw25E2_25E5},
    {0x25F8, 0x25FA, draw25F8_25FA},     {0x25FF, 0x25FF, draw25FF},          {0x2800, 0x28FF, draw2800_28FF},
    {0xE0B0, 0xE0B0, drawE0B0},          {0xE0B1, 0xE0B1, drawE0B1},          {0xE0B2, 0xE0B2, drawE0B2},
    {0xE0B3, 0xE0B3, drawE0B3},          {0xE0B4, 0xE0B4, drawE0B4},          {0xE0B5, 0xE0B5, drawE0B5},
    {0xE0B6, 0xE0B6, drawE0B6},          {0xE0B7, 0xE0B7, drawE0B7},          {0xE0B8, 0xE0B8, drawE0B8},
    {0xE0B9, 0xE0B9, drawE0B9},          {0xE0BA, 0xE0BA, drawE0BA},          {0xE0BB, 0xE0BB, drawE0BB},
    {0xE0BC, 0xE0BC, drawE0BC},          {0xE0BD, 0xE0BD, drawE0BD},          {0xE0BE, 0xE0BE, drawE0BE},
    {0xE0BF, 0xE0BF, drawE0BF},          {0xE0D2, 0xE0D2, drawE0D2},          {0xE0D4, 0xE0D4, drawE0D4},
    {0xF5D0, 0xF60D, drawF5D0_F60D},     {0x1CC1B, 0x1CC1E, draw1CC1B_1CC1E}, {0x1CC21, 0x1CC2F, draw1CC21_1CC2F},
    {0x1CC30, 0x1CC3F, draw1CC30_1CC3F}, {0x1CD00, 0x1CDE5, draw1CD00_1CDE5}, {0x1CE00, 0x1CE00, draw1CE00},
    {0x1CE01, 0x1CE01, draw1CE01},       {0x1CE0B, 0x1CE0B, draw1CE0B},       {0x1CE0C, 0x1CE0C, draw1CE0C},
    {0x1CE16, 0x1CE19, draw1CE16_1CE19}, {0x1CE51, 0x1CE8F, draw1CE51_1CE8F}, {0x1CE90, 0x1CEAF, draw1CE90_1CEAF},
    {0x1FB00, 0x1FB3B, draw1FB00_1FB3B}, {0x1FB3C, 0x1FB67, draw1FB3C_1FB67}, {0x1FB68, 0x1FB6F, draw1FB68_1FB6F},
    {0x1FB70, 0x1FB75, draw1FB70_1FB75}, {0x1FB76, 0x1FB7B, draw1FB76_1FB7B}, {0x1FB7C, 0x1FB97, draw1FB7C_1FB97},
    {0x1FB98, 0x1FB98, draw1FB98},       {0x1FB99, 0x1FB99, draw1FB99},       {0x1FB9A, 0x1FB9F, draw1FB9A_1FB9F},
    {0x1FBA0, 0x1FBAE, draw1FBA0_1FBAE}, {0x1FBAF, 0x1FBAF, draw1FBAF},       {0x1FBBD, 0x1FBBD, draw1FBBD},
    {0x1FBBE, 0x1FBBE, draw1FBBE},       {0x1FBBF, 0x1FBBF, draw1FBBF},       {0x1FBCE, 0x1FBCE, draw1FBCE},
    {0x1FBCF, 0x1FBCF, draw1FBCF},       {0x1FBD0, 0x1FBDF, draw1FBD0_1FBDF}, {0x1FBE0, 0x1FBEF, draw1FBE0_1FBEF},
};

DrawFn findDrawFn(uint32_t cp) {
  if (cp < kRanges[0].min) return nullptr;
  for (const Range& r : kRanges) {
    if (cp < r.min) return nullptr;
    if (cp <= r.max) return r.draw;
  }
  return nullptr;
}

}  // namespace

bool isProceduralCodepoint(uint32_t codepoint) { return findDrawFn(codepoint) != nullptr; }

SpriteBitmap drawCodepoint(uint32_t codepoint, int32_t cellSpan, const CellMetrics& metrics) {
  const DrawFn draw = findDrawFn(codepoint);
  if (draw == nullptr) return {};
  const int width = metrics.cellWidth * std::max(cellSpan, 1);
  const int height = metrics.cellHeight;
  Canvas canvas(width, height);
  draw({codepoint, canvas, width, height, metrics});
  return canvas.toBitmap(metrics.cellHeight, height);
}

SpriteBitmap drawSprite(Sprite sprite, int32_t cellSpan, const CellMetrics& metrics) {
  const int width = metrics.cellWidth * std::max(cellSpan, 1);
  const bool cursorHeight =
      sprite == Sprite::CursorBlock || sprite == Sprite::CursorHollow || sprite == Sprite::CursorBar;
  const int height = cursorHeight ? metrics.cursorHeight : metrics.cellHeight;
  Canvas canvas(width, height);
  const Draw d{0, canvas, width, height, metrics};
  switch (sprite) {
    case Sprite::UnderlineSingle:
      underlineSingle(d);
      break;
    case Sprite::UnderlineDouble:
      underlineDouble(d);
      break;
    case Sprite::UnderlineCurly:
      underlineCurly(d);
      break;
    case Sprite::UnderlineDotted:
      underlineDotted(d);
      break;
    case Sprite::UnderlineDashed:
      underlineDashed(d);
      break;
    case Sprite::Strikethrough:
      strikethrough(d);
      break;
    case Sprite::Overline:
      overline(d);
      break;
    case Sprite::CursorBlock:
      cursorBlock(d);
      break;
    case Sprite::CursorHollow:
      cursorHollow(d);
      break;
    case Sprite::CursorBar:
      cursorBar(d);
      break;
    case Sprite::CursorUnderline:
      cursorUnderline(d);
      break;
    case Sprite::CursorLock:
      cursorLock(d);
      break;
  }
  return canvas.toBitmap(metrics.cellHeight, height);
}

}  // namespace ghostty_android
