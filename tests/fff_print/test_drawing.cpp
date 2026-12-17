#include "libslic3r/Drawing.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/Polyline.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <cstddef>
#include <limits>
#include <stdexcept>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

TEST_CASE("A drawing reaches its requested height without a thin final layer", "[Drawing]")
{
    const auto plan = Drawing::plan_layers(10.01, 0.2, 0.2, 0.08, 0.3, 250.);
    REQUIRE(plan);
    CHECK(plan->count == 50);
    CHECK_THAT(plan->first, WithinAbs(0.2, 1e-9));
    CHECK_THAT(plan->first + (plan->count - 1) * plan->step, WithinAbs(10.01, 1e-9));

    const auto single = Drawing::plan_layers(0.12, 0.2, 0.2, 0.08, 0.3, 250.);
    REQUIRE(single);
    CHECK(single->count == 1);
    CHECK_THAT(single->first, WithinAbs(0.12, 1e-9));

    const auto adjusted = Drawing::plan_layers(0.31, 0.28, 0.2, 0.08, 0.3, 250.);
    REQUIRE(adjusted);
    CHECK(adjusted->count == 2);
    CHECK_THAT(adjusted->step, WithinAbs(0.155, 1e-9));
}

TEST_CASE("The layer planner rejects invalid heights and respects build limits", "[Drawing]")
{
    for (double h : {-1., 0., 0.03, 250.01, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()})
        CHECK_FALSE(Drawing::plan_layers(h, 0.2, 0.2, 0.08, 0.3, 250.));
    CHECK(Drawing::plan_layers(250., 0.2, 0.2, 0.08, 0.3, 250.));
    CHECK_FALSE(Drawing::plan_layers(0.35, 0.2, 0.2, 0.2, 0.3, 250.));
}

TEST_CASE("Directed paths keep stroke order, open ends, retracing and manual closure", "[Drawing]")
{
    const Point a = Point::new_scale(25., 30.), b = Point::new_scale(15., 40.), c = Point::new_scale(90., 50.);
    const Point origin = Point::new_scale(50., 50.);
    const Polylines strokes{{a, b, a, c}, {b, c}, {c, a, b, c}};
    const Flow flow(0.45f, 0.2f, 0.4f);
    const auto paths = Drawing::make_paths(strokes, origin, flow);
    REQUIRE(paths.entities.size() == strokes.size());
    for (size_t i = 0; i < strokes.size(); ++i) {
        const auto *line = dynamic_cast<const ExtrusionPath *>(paths.entities[i]);
        REQUIRE(line != nullptr);
        CHECK_FALSE(line->can_reverse());
        CHECK_FALSE(line->is_loop());
        CHECK_THAT(line->mm3_per_mm, WithinAbs(flow.mm3_per_mm(), 1e-8));
        auto restored = line->polyline.to_polyline();
        restored.translate(origin);
        CHECK(restored.points == strokes[i].points);
    }
}

TEST_CASE("A drawing checks line width, excluded regions and inter-layer travel", "[Drawing]")
{
    const auto p = [](double x, double y) { return Point::new_scale(x, y); };
    const Polygon bed(Points{p(-50,-50), p(50,-50), p(50,50), p(-50,50)});
    const Polygons excluded{Polygon(Points{p(-5,-5), p(5,-5), p(5,5), p(-5,5)})};
    const Polylines around{{p(-10,0), p(-10,10), p(10,10), p(10,0)}};
    CHECK_NOTHROW(Drawing::check_bounds(bed, excluded, around, 0.45, false));
    CHECK_THROWS_AS(Drawing::check_bounds(bed, excluded, around, 0.45, true), std::invalid_argument);
    CHECK_THROWS_AS(Drawing::check_bounds(bed, excluded, {{p(-10,0),p(10,0)}}, 0.45, false), std::invalid_argument);
    CHECK_THROWS_AS(Drawing::check_bounds(bed, {}, {{p(49.9,0),p(40,0)}}, 0.45, false), std::invalid_argument);
    CHECK_THROWS_AS(Drawing::check_bounds(bed, {}, {}, 0.45, false), std::invalid_argument);
    CHECK_THROWS_AS(Drawing::check_bounds(bed, {}, {{p(5,0),p(5,0)}}, 0.45, false), std::invalid_argument);
}

TEST_CASE("Drawing tools build closed shapes from the drag without extra travel", "[Drawing]")
{
    const auto p = [](double x, double y) { return Point::new_scale(x, y); };
    const Point start = p(12, 8), end = p(9, 4);
    const Points corners{start, p(9, 8), end, p(12, 4), start};
    CHECK(Drawing::rectangle(start, end).points == corners);
    CHECK(Drawing::rectangle(start, p(12, 1)).points.empty());

    const Polyline circle = Drawing::oval(start, end, true);
    REQUIRE(circle.points.size() >= 17);
    CHECK(circle.first_point() == end);
    CHECK(circle.last_point() == end);
    for (const Point &point : circle.points)
        CHECK_THAT(point.distance_to(start), WithinAbs(start.distance_to(end), 1.));
    const Polyline ellipse = Drawing::oval(start, end, false);
    REQUIRE(ellipse.points.size() >= 17);
    const size_t quarter = (ellipse.points.size() - 1) / 4;
    CHECK(ellipse.first_point() == ellipse.last_point());
    CHECK(ellipse.first_point() == p(15, 8));
    CHECK(ellipse.points[quarter] == p(12, 12));
    CHECK(ellipse.points[2 * quarter] == p(9, 8));
    CHECK(ellipse.points[3 * quarter] == p(12, 4));
    CHECK(Drawing::oval(start, start, true).points.empty());
    CHECK(Drawing::oval(start, p(1, 8), false).points.empty());
}

TEST_CASE("Freehand smoothing softens corners without moving endpoints or losing the original", "[Drawing]")
{
    const auto p = [](double x, double y) { return Point::new_scale(x, y); };
    const Polyline raw{p(0, 0), p(10, 0), p(10, 10)};
    CHECK(Drawing::smooth_freehand(raw, 0).points == raw.points);
    const auto light = Drawing::smooth_freehand(raw, 25);
    const auto smooth = Drawing::smooth_freehand(raw, 100);
    REQUIRE(smooth.points.size() > 3);
    CHECK(smooth.first_point() == raw.first_point());
    CHECK(smooth.last_point() == raw.last_point());
    CHECK(smooth.length() < light.length());
    CHECK(light.length() < raw.length());
    CHECK(raw.points.size() == 3);
    const Polyline closed{p(0, 0), p(10, 0), p(10, 10), p(0, 0)};
    const auto loop = Drawing::smooth_freehand(closed, 100);
    REQUIRE(loop.points.size() > 3);
    CHECK(loop.first_point() == closed.first_point());
    CHECK(loop.last_point() == closed.first_point());
    for (size_t i = 1; i < loop.points.size(); ++i)
        CHECK(loop.points[i] != loop.points[i - 1]);
    const Polyline short_line{p(1, 1), p(1, 1.01)};
    CHECK(Drawing::smooth_freehand(short_line, 100).points == short_line.points);
    const Polyline jitter{p(0, 0), p(1, 0.03), p(2, -0.02), p(3, 0)};
    CHECK(Drawing::smooth_freehand(jitter, 100).points.size() == 2);
}

TEST_CASE("Editing a drawing point preserves connected ends and rejects collapsed segments", "[Drawing]")
{
    const auto p = [](double x, double y) { return Point::new_scale(x, y); };
    Polyline line{p(0,0), p(3,0)};
    CHECK_FALSE(Drawing::edit_point(line, 1, std::nullopt));
    CHECK_FALSE(Drawing::edit_point(line, 1, p(0,0)));
    REQUIRE(Drawing::insert_point(line, 1, p(1,0)));
    REQUIRE(Drawing::edit_point(line, 1, p(1,1)));
    CHECK(line.points[1] == p(1,1));
    REQUIRE(Drawing::edit_point(line, 1, std::nullopt));
    CHECK(line.first_point() == p(0,0));
    CHECK(line.last_point() == p(3,0));
    Polyline loop = Drawing::rectangle(p(0,0), p(8,5));
    REQUIRE(Drawing::edit_point(loop, 0, p(1,1)));
    CHECK(loop.last_point() == p(1,1));
    REQUIRE(Drawing::insert_point(loop, 4, p(0,2)));
    CHECK(loop.points[4] == p(0,2));
    REQUIRE(Drawing::edit_point(loop, 0, std::nullopt));
    CHECK(loop.first_point() == p(8,0));
    CHECK(loop.last_point() == loop.first_point());
    CHECK_FALSE(Drawing::insert_point(loop, 1, loop.first_point()));
    CHECK_FALSE(Drawing::edit_point(loop, 100, p(2,2)));
}
