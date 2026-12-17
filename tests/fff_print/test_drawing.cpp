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
