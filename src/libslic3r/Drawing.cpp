#include "Drawing.hpp"

#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "Config.hpp"
#include "Emboss.hpp"
#include "ExtrusionEntity.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "Exception.hpp"
#include "Flow.hpp"
#include <iomanip>
#include <locale>
#include <sstream>
#include "I18N.hpp"
#include "Layer.hpp"
#include "Model.hpp"
#include "Point.hpp"
#include "Polygon.hpp"
#include "Print.hpp"
#include "PrintConfig.hpp"
#include "Slicing.hpp"
#include "TriangleMesh.hpp"
#include "libslic3r.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace Slic3r::Drawing {

// The regular volume configuration travels through project 3MF, undo and copies.
// Store original samples in scaled integers so turning smoothing off is lossless.
static constexpr const char *recipe_key = "orca_drawing_v1";

Polylines Recipe::paths() const
{
    Polylines result;
    for (const Stroke &stroke : raw)
        result.push_back(stroke.freehand ? smooth_freehand(stroke.raw, smoothing) : stroke.raw);
    return result;
}

void store_recipe(ModelVolume &volume, const Recipe &recipe, const Vec2d &center)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(17) << recipe.height << ' ' << recipe.smoothing << ' '
        << center.x() << ' ' << center.y() << ' ' << recipe.raw.size();
    for (const Stroke &stroke : recipe.raw) {
        out << ' ' << stroke.freehand << ' ' << stroke.raw.size();
        for (const Point &p : stroke.raw.points)
            out << ' ' << p.x() << ' ' << p.y();
    }
    volume.config.set_key_value(recipe_key, new ConfigOptionString(out.str()));
}

std::optional<Recipe> load_recipe(const ModelVolume &volume)
{
    if (!volume.config.has(recipe_key))
        return std::nullopt;
    const auto &value = volume.config.get().opt_string(recipe_key);
    if (value.empty())
        return std::nullopt;
    std::istringstream in(value);
    in.imbue(std::locale::classic());
    Recipe recipe;
    size_t count, remaining = 1000000;
    if (!(in >> recipe.height >> recipe.smoothing >> recipe.center.x() >> recipe.center.y() >> count) ||
        !std::isfinite(recipe.height) || recipe.height <= 0. || recipe.height > 1000000. ||
        recipe.smoothing < 0 || recipe.smoothing > 100 || !recipe.center.allFinite() ||
        recipe.center.cwiseAbs().maxCoeff() > 1000000. || count == 0 || count > remaining / 2)
        return std::nullopt;
    for (size_t i = 0; i < count; ++i) {
        Stroke stroke;
        size_t n;
        if (!(in >> stroke.freehand >> n) || n < 2 || n > remaining)
            return std::nullopt;
        remaining -= n;
        for (size_t j = 0; j < n; ++j) {
            Point p;
            if (!(in >> p.x() >> p.y()) || p.cast<double>().cwiseAbs().maxCoeff() > scale_(1000000.) ||
                (j && stroke.raw.last_point() == p))
                return std::nullopt;
            stroke.raw.points.push_back(p);
        }
        recipe.raw.push_back(std::move(stroke));
    }
    in >> std::ws;
    if (!in.eof())
        return std::nullopt;
    return recipe;
}

void apply_plate_paths(PrintObject &job)
{
    const auto &volumes = job.model_object()->volumes;
    for (const ModelVolume *volume : volumes) {
        if (!volume->config.has(recipe_key) || volume->config.get().opt_string(recipe_key).empty())
            continue;
        const auto recipe = load_recipe(*volume);
        if (!recipe)
            throw SlicingError(_u8L("Invalid drawing data in the project."));
        const Transform3d tr = job.trafo_centered() * volume->get_matrix();
        if (volumes.size() != 1 || !volume->is_model_part() || volume->is_any_painted() ||
            std::abs(tr.linear()(2,0)) > 1e-7 || std::abs(tr.linear()(2,1)) > 1e-7 ||
            std::abs(tr.linear()(0,2)) > 1e-7 || std::abs(tr.linear()(1,2)) > 1e-7 ||
            job.print()->config().belt_printer.value || job.print()->config().spiral_mode.value)
            throw SlicingError(_u8L("Keep drawings upright, unpainted and separate, with spiral and belt modes off."));

        Polylines paths = recipe->paths();
        const Point origin = Point::new_scale(recipe->center);
        for (auto &line : paths)
            line.translate(-origin);
        // Project files are untrusted. Never extrude a stored path outside the actual mesh.
        if (!diff_pl(paths, volume->mesh().horizontal_projection()).empty())
            throw SlicingError(_u8L("The drawing no longer fits its mesh. Update it in Drawing mode."));
        for (auto &line : paths)
            for (Point &p : line.points) {
                const Vec3d q = tr * Vec3d(unscale_(p.x()), unscale_(p.y()), 0.);
                p = Point::new_scale(q.x(), q.y());
            }
        for (Layer *layer : job.layers()) {
            if (layer->region_count() != 1)
                throw SlicingError(_u8L("Drawing mode needs one print region per layer."));
            LayerRegion &region = *layer->get_region(0);
            region.fills.clear();
            region.perimeters.clear();
            region.perimeters.append(make_paths(paths, Point(0, 0), region.flow(frExternalPerimeter)));
        }
    }
}

bool edit_point(Polyline &line, size_t index, std::optional<Point> replacement)
{
    auto &points = line.points;
    if (points.size() < 2 || index >= points.size())
        return false;
    const bool closed = points.front() == points.back();
    if (closed && index == points.size() - 1)
        index = 0;
    const size_t count = points.size() - size_t(closed);
    if (replacement) {
        if ((index > 0 && points[index - 1] == *replacement) ||
            (index + 1 < points.size() && points[index + 1] == *replacement) ||
            (closed && index == 0 && points[count - 1] == *replacement))
            return false;
        points[index] = *replacement;
    } else {
        if (count <= (closed ? 3u : 2u))
            return false;
        if ((closed || (index > 0 && index + 1 < count)) && points[(index + count - 1) % count] == points[(index + 1) % count])
            return false;
        points.erase(points.begin() + index);
    }
    if (closed)
        points.back() = points.front();
    return true;
}

bool insert_point(Polyline &line, size_t before, const Point &point)
{
    auto &points = line.points;
    if (before == 0 || before >= points.size() || points[before - 1] == point || points[before] == point)
        return false;
    points.insert(points.begin() + before, point);
    return true;
}

TriangleMesh plate_mesh(const Polylines &strokes, double width, double height)
{
    if (strokes.empty() || !std::isfinite(width) || !std::isfinite(height) || width <= 0. || height <= 0.)
        throw std::invalid_argument(_u8L("The drawing needs strokes, a positive line width and a positive height."));

    // Offset the strokes as lines so closed contours stay hollow. Union their
    // footprints before extrusion to avoid internal faces at crossings.
    const auto footprint = union_ex(offset(strokes, float(scale_(0.5 * width)), jtRound, scale_(0.01), etOpenRound));
    if (footprint.empty())
        throw std::invalid_argument(_u8L("The drawing is too small to make a model."));
    Emboss::ProjectScale projection(std::make_unique<Emboss::ProjectZ>(scale_(height)), SCALING_FACTOR);
    TriangleMesh mesh(Emboss::polygons2model(footprint, projection));
    if (mesh.empty() || !mesh.stats().manifold() || mesh.volume() <= 0.)
        throw std::invalid_argument(_u8L("Could not make a closed drawing mesh. Check the line width and intersections."));
    return mesh;
}

Polyline rectangle(const Point &start, const Point &opposite)
{
    if (start.x() == opposite.x() || start.y() == opposite.y())
        return {};
    return {start, Point(opposite.x(), start.y()), opposite, Point(start.x(), opposite.y()), start};
}

Polyline oval(const Point &center, const Point &handle, bool circle)
{
    const Vec2d delta = (handle - center).cast<double>();
    const double rx = circle ? delta.norm() : std::abs(delta.x());
    const double ry = circle ? rx : std::abs(delta.y());
    if (rx == 0. || ry == 0.)
        return {};

    // A multiple of four includes all ellipse extrema. Bound chord error by
    // 0.02 mm for normal beds, with a ceiling for exceptionally large machines.
    const double angle = std::atan2(delta.y(), delta.x());
    const double step = std::acos(std::max(0., 1. - scale_(0.02) / std::max(rx, ry)));
    const int count = 4 * int(std::clamp(std::ceil(PI / (4. * step)), 4., 1024.));
    Polyline line;
    line.points.reserve(count + 1);
    for (int i = 0; i < count; ++i) {
        const double t = (circle ? angle : 0.) + 2. * PI * i / count;
        line.append(Point(center.x() + rx * std::cos(t), center.y() + ry * std::sin(t)));
    }
    line.points.push_back(line.first_point());
    return line;
}

Polyline smooth_freehand(const Polyline &raw, int percent)
{
    if (percent <= 0 || raw.points.size() < 3)
        return raw;
    const double strength = std::min(percent, 100) / 100.;
    Polyline path = raw;
    // Filter tiny hand movements in plate units, independent of zoom. Never
    // simplify a small closed stroke down to a point or an out-and-back line.
    path.simplify(scale_(0.12 * strength));
    if (path.points.size() < 2 || (raw.first_point() == raw.last_point() && path.points.size() < 4))
        return raw;

    // Replace each corner with a quadratic Bezier. Limit the trim to half of
    // either adjacent segment so neighboring curves cannot cross on that edge.
    Polyline result;
    result.append(path.first_point());
    for (size_t i = 1; i + 1 < path.points.size(); ++i) {
        const Vec2d vertex = path.points[i].cast<double>();
        const Vec2d a = path.points[i - 1].cast<double>() - vertex;
        const Vec2d b = path.points[i + 1].cast<double>() - vertex;
        const double trim = strength * std::min({scale_(3.), a.norm() * 0.5, b.norm() * 0.5});
        if (trim < scale_(0.01) || a.dot(b) > 0.98 * a.norm() * b.norm()) {
            result.append(path.points[i]);
            continue;
        }
        const Vec2d u = a.normalized() * trim;
        const Vec2d v = b.normalized() * trim;
        const int steps = std::max(2, int(std::ceil(std::sqrt(trim / scale_(0.04)))));
        for (int j = 0; j <= steps; ++j) {
            const double t = double(j) / steps;
            const Vec2d p = vertex + (1. - t) * (1. - t) * u + t * t * v;
            result.append(Point(p));
        }
    }
    result.append(path.last_point());
    return result;
}

// Preserve the first layer where possible. Spread the remainder over all
// subsequent layers instead of leaving a thin sliver at the top.
std::optional<Layers> plan_layers(double height, double first, double nominal, double minimum,
                                  double maximum, double build_height)
{
    for (double value : {height, first, nominal, minimum, maximum, build_height})
        if (!std::isfinite(value) || value <= 0.)
            return std::nullopt;
    if (height > build_height || height < minimum || maximum < minimum ||
        height / minimum > std::numeric_limits<int>::max() - 1.)
        return std::nullopt;

    auto fit = [&](double span) -> int {
        const double fewest = std::ceil(span / maximum - 1e-9);
        const double most   = std::floor(span / minimum + 1e-9);
        if (most < 1 || most < fewest)
            return 0;
        return int(std::clamp(std::round(span / nominal), std::max(1., fewest), most));
    };

    if (first >= minimum && first <= maximum && height > first) {
        const int remaining = fit(height - first);
        if (remaining > 0)
            return Layers{1 + remaining, first, (height - first) / remaining};
    }
    if (height <= maximum)
        return Layers{1, height, height};
    const int count = fit(height);
    if (!count)
        return std::nullopt;
    return Layers{count, height / count, height / count};
}

std::optional<Layers> plan_layers(const DynamicPrintConfig &config, double height)
{
    return plan_layers(height, config.opt_float("initial_layer_print_height"), config.opt_float("layer_height"),
                       Slicing::min_layer_height_from_nozzle(config, 1), Slicing::max_layer_height_from_nozzle(config, 1),
                       config.opt_float("printable_height"));
}

void check_bounds(const Polygon &plate, const Polygons &excluded, const Polylines &strokes, double width, bool repeat)
{
    if (strokes.empty())
        throw std::invalid_argument(_u8L("Draw a path before exporting."));
    for (const Polyline &stroke : strokes)
        if (stroke.points.size() < 2 || std::adjacent_find(stroke.points.begin(), stroke.points.end()) != stroke.points.end())
            throw std::invalid_argument(_u8L("Every stroke must contain at least two distinct points."));

    // Include travel between strokes, including the return to the start on
    // subsequent layers. Test whole segments, not just the sampled endpoints.
    Polylines moves = strokes;
    for (size_t i = 1; i < strokes.size() + size_t(repeat); ++i) {
        const Point &from = strokes[i - 1].last_point();
        const Point &to   = strokes[i % strokes.size()].first_point();
        if (from != to)
            moves.emplace_back(from, to);
    }
    const float radius = float(scale_(width * 0.5));
    const Polygons bed = radius > 0 ? offset(plate, -radius) : Polygons{plate};
    if (bed.empty() || !diff_pl(moves, bed).empty())
        throw std::invalid_argument(_u8L("The drawing or a travel move extends beyond the printable area."));
    for (const Polygon &region : excluded)
        if (!intersection_pl(moves, radius > 0 ? offset(region, radius) : Polygons{region}).empty())
            throw std::invalid_argument(_u8L("The drawing or a travel move crosses an excluded area."));
}

ExtrusionEntityCollection make_paths(const Polylines &strokes, const Point &origin, const Flow &flow)
{
    // One island keeps the supplied order. GCode flattens the collection
    // and emits its oriented paths directly, with travel between them.
    ExtrusionEntityCollection island;
    for (const Polyline &stroke : strokes) {
        Polyline local = stroke;
        local.translate(-origin);
        ExtrusionPathOriented line(erExternalPerimeter, flow.mm3_per_mm(), flow.width(), flow.height());
        line.polyline = Polyline3(local);
        island.append(std::move(line));
    }
    return island;
}

void export_gcode(const DynamicPrintConfig &profile, const Polylines &strokes, double height, const std::string &path)
{
    if (profile.opt_bool("belt_printer") || profile.option<ConfigOptionFloats>("nozzle_diameter")->size() != 1)
        throw std::invalid_argument(_u8L("Drawing mode requires a single-nozzle, non-belt printer."));
    const auto plan = plan_layers(profile, height);
    if (!plan)
        throw std::invalid_argument(_u8L("Choose a height that fits the printer and its layer height limits."));
    DynamicPrintConfig config = profile;
    config.opt_float("initial_layer_print_height") = plan->first;
    config.opt_float("layer_height")               = plan->step;
    config.set_deserialize_strict({{"wall_loops", 1}, {"top_shell_layers", 0}, {"bottom_shell_layers", 0},
                                   {"sparse_infill_density", "0%"}, {"skirt_loops", 0}, {"raft_layers", 0},
                                   {"enable_support", false}, {"enable_prime_tower", false}, {"spiral_mode", false},
                                   {"range_spiral_mode", false}, {"elefant_foot_compensation", 0.},
                                   {"outer_wall_filament_id", 1}, {"inner_wall_filament_id", 1},
                                   {"reduce_crossing_wall", false}, {"precise_z_height", false}});
    config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());
    config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btNoBrim));
    config.set_key_value("draft_shield", new ConfigOptionEnum<DraftShield>(dsDisabled));
    config.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
    config.set_key_value("enable_arc_fitting", new ConfigOptionEnum<ArcFittingMode>(ArcFittingMode::Disabled));
    for (const char *key : {"filament_shrink", "filament_shrinkage_compensation_z"}) {
        auto &values = config.option<ConfigOptionPercents>(key)->values;
        std::fill(values.begin(), values.end(), 100.);
    }

    // Build an isolated, single-region job to let Orca resolve the machine
    // scripts, tools, layer schedule and flow. Replace its temporary walls
    // after simplification and before G-code generation.
    const double nozzle = config.opt_float("nozzle_diameter", 0);
    const Polygon plate(get_bed_shape(config));
    Polygons excluded;
    for (const auto &region : get_bed_excluded_regions(config))
        excluded.push_back(region.polygon);
    check_bounds(plate, excluded, strokes, 0., plan->count > 1);
    const BoundingBox bounds = get_extents(strokes);
    const Vec2d span = bounds.size().cast<double>() * SCALING_FACTOR;
    const Vec2d center = bounds.center().cast<double>() * SCALING_FACTOR;
    Model model;
    ModelObject *object = model.add_object();
    object->name = "Drawing";
    object->add_volume(make_cube(std::max(span.x() + nozzle, 4 * nozzle), std::max(span.y() + nozzle, 4 * nozzle), height));
    object->center_around_origin();
    object->add_instance()->set_offset(Vec3d(center.x(), center.y(), 0.));
    object->ensure_on_bed();

    Print print;
    print.set_status_silent();
    print.apply(model, config);
    const auto error = print.validate();
    if (!error.string.empty())
        throw std::runtime_error(error.string);
    print.process();

    const auto invalid_job = _u8L("The current preset cannot produce the requested drawing layers.");
    if (print.objects().size() != 1)
        throw std::runtime_error(invalid_job);
    PrintObject &job = *print.get_object(0);
    if (job.instances().size() != 1 || job.layers().size() != size_t(plan->count) || !job.support_layers().empty() ||
        std::abs(job.layers().back()->print_z - height) > 0.0005)
        throw std::runtime_error(invalid_job);

    double checked_width = 0.;
    for (Layer *layer : job.layers()) {
        if (layer->region_count() != 1)
            throw std::runtime_error(invalid_job);
        LayerRegion &region = *layer->get_region(0);
        const Flow flow = region.flow(frExternalPerimeter);
        if (flow.width() > checked_width + 1e-6) {
            check_bounds(plate, excluded, strokes, flow.width(), plan->count > 1);
            checked_width = flow.width();
        }
        region.fills.clear();
        region.perimeters.clear();
        region.perimeters.append(make_paths(strokes, job.instances().front().shift, flow));
    }
    print.export_gcode(path, nullptr, nullptr);
}

} // namespace Slic3r::Drawing
