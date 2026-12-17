#pragma once

#include "Point.hpp"
#include "Polyline.hpp"
#include "Polygon.hpp"

#include <optional>
#include <string>

namespace Slic3r {
class DynamicPrintConfig;
class ExtrusionEntityCollection;
class Flow;

namespace Drawing {

Polyline rectangle(const Point &start, const Point &opposite);
// A circle starts at the rim point. An ellipse uses the dragged box's half-axes.
Polyline oval(const Point &center, const Point &handle, bool circle);
Polyline smooth_freehand(const Polyline &raw, int percent);

struct Layers {
    int    count;
    double first;
    double step;
};

std::optional<Layers> plan_layers(double height, double first, double nominal, double minimum,
                                  double maximum, double build_height);

std::optional<Layers> plan_layers(const DynamicPrintConfig &config, double height);

ExtrusionEntityCollection make_paths(const Polylines &strokes, const Point &origin, const Flow &flow);
void check_bounds(const Polygon &plate, const Polygons &excluded, const Polylines &strokes, double width, bool repeat);

// The input strokes are in absolute, scaled plate coordinates. Each stroke is
// one directed centerline, including when its endpoints coincide.
void export_gcode(const DynamicPrintConfig &config, const Polylines &strokes, double height, const std::string &path);

} // namespace Drawing
} // namespace Slic3r
