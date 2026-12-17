#include "DrawingDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "GUI_Utils.hpp"
#include "GUI_ObjectList.hpp"
#include "MainFrame.hpp"
#include "PartPlate.hpp"
#include "Plater.hpp"
#include "Selection.hpp"
#include "I18N.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/TextInput.hpp"
#include "format.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Drawing.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Line.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/libslic3r.h"

#include <wx/brush.h>
#include <wx/busycursor.h>
#include <wx/colour.h>
#include <wx/cursor.h>
#include <wx/dcbuffer.h>
#include <wx/event.h>
#include <wx/filedlg.h>
#include <wx/gdicmn.h>
#include <wx/panel.h>
#include <wx/pen.h>
#include <wx/sizer.h>
#include <wx/slider.h>
#include <wx/stattext.h>
#include <wx/string.h>
#include <wx/textctrl.h>
#include <wx/window.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace Slic3r::GUI {
namespace {

class DrawingDialog final : public DPIDialog
{
    const DynamicPrintConfig &config;
    const Polygon bed;
    const BoundingBox bounds;
    const std::vector<BedExcludeRegion> exclusions;
    enum class Tool { Freehand, Line, Polyline, Rectangle, Circle, Ellipse, Zoom, Edit };
    Tool tool = Tool::Freehand;
    std::vector<::Button *> tools;
    wxStaticText *hint;
    wxStaticText *zoom_label;
    wxStaticText *smooth_label;
    wxSlider *smoothing;

    struct Stroke {
        Polyline raw;
        bool freehand;
    };
    using Sketch = std::vector<Stroke>;
    Sketch originals;
    std::deque<Sketch> undo, redo;
    struct Vertex { size_t stroke, point; };
    std::optional<Vertex> selected;
    std::optional<Polyline> before_drag;
    wxPoint drag_start;
    ::TextInput *point_x;
    ::TextInput *point_y;
    ::Button *apply_point;
    ::Button *remove_point;
    ::Button *remove_stroke;

    // A mesh is immutable while in use by Prepare. A replaced or deleted mesh
    // cannot accidentally give its edit data to another object with the same name.
    struct SavedDrawing {
        Sketch raw;
        int smoothing;
        double height;
        Vec2d center;
    };
    using MeshKey = std::weak_ptr<const TriangleMesh>;
    static auto &drawings()
    {
        static std::map<MeshKey, SavedDrawing, std::owner_less<MeshKey>> data;
        for (auto it = data.begin(); it != data.end(); ) {
            if (it->first.expired())
                it = data.erase(it);
            else
                ++it;
        }
        return data;
    }
    int object_index = -1;
    MeshKey original_mesh;
    Polygons other_objects;
    Polylines strokes; // The same processed centerlines feed both previews and G-code.
    Polyline pending;
    std::optional<Point> hover;
    Point anchor;
    double zoom = 1.;
    Vec2d center;
    bool panning = false;
    bool middle_pan = false;
    bool moved = false;
    wxPoint pan_start;
    Vec2d pan_center;
    wxPanel *canvas;
    wxPanel *preview;
    ::TextInput *height;
    wxStaticText *summary;
    wxStaticText *position;
    DialogButtons *buttons;

    // A single transform for display and sampling preserves aspect ratio and
    // supports both corner-origin and center-origin printer profiles.
    double scale() const
    {
        const wxSize area = canvas->GetClientSize();
        return zoom * std::max(1e-12, std::min(double(area.x - FromDIP(28)) / bounds.size().x(),
                                              double(area.y - FromDIP(28)) / bounds.size().y()));
    }

    wxPoint midpoint() const
    {
        const wxSize area = canvas->GetClientSize();
        return {area.x / 2, area.y / 2};
    }

    wxPoint screen(const Point &p) const
    {
        const Vec2d d = (p.cast<double>() - center) * scale();
        return midpoint() + wxPoint(int(std::round(d.x())), -int(std::round(d.y())));
    }

    Vec2d offset(const wxPoint &delta) const
    {
        return Vec2d(delta.x, -delta.y) / scale();
    }

    Point sample(const wxPoint &p) const
    {
        const Vec2d plate = center + offset(p - midpoint());
        return Point(plate);
    }

    void refresh_view()
    {
        // Keep the center inside the bed's bounding box after a large drag.
        center = center.cwiseMax(bounds.min.cast<double>()).cwiseMin(bounds.max.cast<double>());
        zoom_label->SetLabel(wxString::Format("%.0f%%", zoom * 100.));
        hover.reset();
        canvas->Refresh();
    }

    void zoom_at(const wxPoint &cursor, double factor)
    {
        if (canvas->HasCapture())
            return;
        const wxPoint delta = cursor - midpoint();
        const Vec2d fixed = center + offset(delta);
        zoom = std::clamp(zoom * factor, 1., 32.);
        if (zoom == 1.)
            center = bounds.center().cast<double>();
        else
            center = fixed - offset(delta);
        refresh_view();
    }

    double target() const
    {
        double value = 0.;
        return height->GetTextCtrl()->GetValue().ToDouble(&value) && std::isfinite(value) ? value : 0.;
    }

    void update()
    {
        const auto plan = Drawing::plan_layers(config, target());
        if (plan) {
            // TRN: Number of printed layers and height in millimeters.
            summary->SetLabel(format_wxstr(_L("Layers: %1%\nFirst layer: %2% mm\nLayer height: %3% mm"),
                                           plan->count, wxString::Format("%.3f", plan->first), wxString::Format("%.3f", plan->step)));
        } else {
            summary->SetLabel(_L("Height outside printer or layer limits."));
            summary->Wrap(FromDIP(205));
        }
        const bool editing = tool == Tool::Polyline && !pending.empty();
        buttons->GetButtonFromIndex(0)->Enable(editing || !undo.empty());
        buttons->GetButtonFromIndex(1)->Enable(!editing && !redo.empty());
        const Polyline *last = editing ? &pending : (originals.empty() ? nullptr :
                               &originals[selected ? selected->stroke : originals.size() - 1].raw);
        buttons->GetButtonFromIndex(2)->Enable(last && last->size() > 2 && last->first_point() != last->last_point());
        buttons->GetButtonFromIndex(3)->Enable(editing || !strokes.empty());
        const bool ready = (!strokes.empty() || pending.size() > 1) && plan.has_value() && !before_drag;
        buttons->GetButtonFromIndex(4)->Enable(ready);
        buttons->GetButtonFromIndex(5)->Enable(ready);
        show_point();
        canvas->Refresh();
        preview->Refresh();
    }

    Polyline processed(const Stroke &stroke) const
    {
        return stroke.freehand ? Drawing::smooth_freehand(stroke.raw, smoothing->GetValue()) : stroke.raw;
    }

    void rebuild()
    {
        smooth_label->SetLabel(wxString::Format("%d%%", smoothing->GetValue()));
        strokes.clear();
        for (const Stroke &s : originals)
            strokes.push_back(processed(s));
        update();
    }

    void remember()
    {
        if (undo.size() >= 32)
            undo.pop_front();
        undo.push_back(originals);
        if (before_drag)
            undo.back()[selected->stroke].raw = *before_drag;
        redo.clear();
    }

    void history(bool forward)
    {
        if (before_drag || canvas->HasCapture())
            return;
        if (!pending.empty()) {
            if (!forward) {
                pending.points.pop_back();
                hover.reset();
                update();
            }
            return;
        }
        auto &from = forward ? redo : undo;
        auto &to = forward ? undo : redo;
        if (from.empty())
            return;
        selected.reset();
        to.push_back(std::move(originals));
        originals = std::move(from.back());
        from.pop_back();
        rebuild();
    }

    void show_point()
    {
        const bool active = selected.has_value();
        point_x->Enable(active);
        point_y->Enable(active);
        apply_point->Enable(active);
        remove_stroke->Enable(active);
        remove_point->Enable(false);
        if (!active) {
            point_x->GetTextCtrl()->ChangeValue("");
            point_y->GetTextCtrl()->ChangeValue("");
            return;
        }
        const Polyline &line = originals[selected->stroke].raw;
        const Point &p = line.points[selected->point];
        point_x->GetTextCtrl()->ChangeValue(wxString::FromDouble(unscale_(p.x()), 4));
        point_y->GetTextCtrl()->ChangeValue(wxString::FromDouble(unscale_(p.y()), 4));
        remove_point->Enable(line.size() > (line.first_point() == line.last_point() ? 4u : 2u));
    }

    void change_point(bool erase)
    {
        if (!selected || before_drag)
            return;
        std::optional<Point> value;
        if (!erase) {
            double x, y;
            if (!point_x->GetTextCtrl()->GetValue().ToDouble(&x) || !point_y->GetTextCtrl()->GetValue().ToDouble(&y) ||
                !std::isfinite(x) || !std::isfinite(y) || x < unscale_(bounds.min.x()) || x > unscale_(bounds.max.x()) ||
                y < unscale_(bounds.min.y()) || y > unscale_(bounds.max.y()) || !bed.contains(Point::new_scale(x, y))) {
                show_error(this, _L("Enter X and Y coordinates inside the printable area."));
                return;
            }
            value = Point::new_scale(x, y);
        }
        const size_t s = selected->stroke;
        Polyline line = originals[s].raw;
        if (!Drawing::edit_point(line, selected->point, value)) {
            show_error(this, _L("This edit would collapse a segment or leave too few points. You can delete the whole stroke instead."));
            return;
        }
        remember();
        originals[s].raw = std::move(line);
        strokes[s] = processed(originals[s]);
        if (erase)
            selected.reset();
        update();
    }

    // Hit-test the editable source points, including the closing edge. The
    // tolerance stays constant in screen pixels as the zoom changes.
    void pick_point(const Point &p, bool allow_insert)
    {
        selected.reset();
        const double radius = FromDIP(7) / scale();
        double nearest = radius;
        for (size_t s = 0; s < originals.size(); ++s) {
            const Points &pts = originals[s].raw.points;
            const size_t count = pts.size() - size_t(pts.front() == pts.back());
            for (size_t i = 0; i < count; ++i) {
                const double distance = pts[i].distance_to(p);
                if (distance <= nearest) {
                    nearest = distance;
                    selected = Vertex{s, i};
                }
            }
        }
        if (!allow_insert || selected)
            return;

        Point projection;
        for (size_t s = 0; s < originals.size(); ++s) {
            const Points &pts = originals[s].raw.points;
            for (size_t i = 1; i < pts.size(); ++i) {
                const Point q = p.projection_onto(Line(pts[i - 1], pts[i]));
                const double distance = q.distance_to(p);
                if (distance <= nearest && q != pts[i - 1] && q != pts[i]) {
                    nearest = distance;
                    projection = q;
                    selected = Vertex{s, i};
                }
            }
        }
        if (selected) {
            auto &line = originals[selected->stroke].raw;
            before_drag = line;
            Drawing::insert_point(line, selected->point, projection);
            strokes[selected->stroke] = processed(originals[selected->stroke]);
        }
    }

    void edit_mouse(wxMouseEvent &event, const Point &p)
    {
        if (before_drag) {
            if (event.RightDown() || (!event.LeftIsDown() && !event.LeftUp())) {
                cancel_stroke();
                return;
            }
            const size_t s = selected->stroke;
            Polyline &line = originals[s].raw;
            const wxPoint delta = event.GetPosition() - drag_start;
            if ((std::abs(delta.x) + std::abs(delta.y) >= FromDIP(2)) && bed.contains(p) &&
                Drawing::edit_point(line, selected->point, p))
                strokes[s] = processed(originals[s]);
            if (event.LeftUp()) {
                if (line.points != before_drag->points)
                    remember();
                before_drag.reset();
                release();
            }
            update();
        } else if (event.LeftDown() || event.RightDown()) {
            canvas->SetFocus();
            pick_point(p, event.LeftDown());
            if (selected && event.LeftDown()) {
                if (!before_drag)
                    before_drag = originals[selected->stroke].raw;
                drag_start = event.GetPosition();
                if (!canvas->HasCapture())
                    canvas->CaptureMouse();
            }
            update();
            if (selected && event.RightDown() && remove_point->IsEnabled())
                change_point(true);
        }
    }

    void release()
    {
        panning = false;
        if (canvas->HasCapture())
            canvas->ReleaseMouse();
    }

    void cancel_stroke()
    {
        if (before_drag) {
            const size_t s = selected->stroke;
            originals[s].raw = std::move(*before_drag);
            strokes[s] = processed(originals[s]);
            before_drag.reset();
            selected.reset();
        }
        pending = Polyline();
        hover.reset();
        release();
        update();
    }

    void finish_stroke()
    {
        if (pending.points.size() > 1) {
            remember();
            originals.push_back({std::move(pending), tool == Tool::Freehand});
            strokes.push_back(processed(originals.back()));
        }
        cancel_stroke();
    }

    void select_tool(Tool next)
    {
        if (tool != next && tool == Tool::Polyline)
            finish_stroke();
        tool = next;
        selected.reset();
        for (size_t i = 0; i < tools.size(); ++i) {
            tools[i]->SetStyle(Tool(i) == tool ? ButtonStyle::Confirm : ButtonStyle::Regular, ButtonType::Window);
            tools[i]->Refresh();
        }
        canvas->SetCursor(wxCursor(tool == Tool::Zoom ? wxCURSOR_HAND : wxCURSOR_CROSS));
        switch (tool) {
        case Tool::Freehand:  hint->SetLabel(_L("Drag to draw a freehand stroke.")); break;
        case Tool::Line:      hint->SetLabel(_L("Drag from the start of the line to its end.")); break;
        case Tool::Polyline:  hint->SetLabel(_L("Click each point. Right-click or press Enter to finish.")); break;
        case Tool::Rectangle: hint->SetLabel(_L("Drag between opposite corners.")); break;
        case Tool::Circle:    hint->SetLabel(_L("Drag from the center to the starting point on the circle.")); break;
        case Tool::Ellipse:   hint->SetLabel(_L("Drag from the center to a corner of the bounding box.")); break;
        case Tool::Edit:      hint->SetLabel(_L("Drag a point to move it. Click a segment to insert a point. Right-click a point to delete it.")); break;
        case Tool::Zoom:      hint->SetLabel(_L("Click to zoom in, right-click to zoom out, or drag to pan.")); break;
        }
        update();
        Layout();
    }

    void record(wxMouseEvent &event)
    {
        const wxPoint mouse = event.GetPosition();
        if (panning) {
            const bool done = middle_pan ? event.MiddleUp() : event.LeftUp();
            if (!done && !(middle_pan ? event.MiddleIsDown() : event.LeftIsDown())) {
                release();
                return;
            }
            const wxPoint delta = mouse - pan_start;
            moved = moved || std::abs(delta.x) + std::abs(delta.y) >= FromDIP(3);
            if (moved && zoom > 1.) {
                center = pan_center - offset(delta);
                refresh_view();
            }
            if (done) {
                release();
                if (!moved && !middle_pan)
                    zoom_at(mouse, 2.);
            }
            return;
        }
        if (event.MiddleDown() || (tool == Tool::Zoom && event.LeftDown())) {
            if (canvas->HasCapture())
                return;
            panning = true;
            middle_pan = event.MiddleDown();
            moved = false;
            pan_start = mouse;
            pan_center = center;
            canvas->CaptureMouse();
            return;
        }
        if (tool == Tool::Edit) {
            const Point p = sample(mouse);
            position->SetLabel(wxString::Format("X %.2f   Y %.2f mm", unscale_(p.x()), unscale_(p.y())));
            edit_mouse(event, p);
            return;
        }
        if (event.RightDown()) {
            if (tool == Tool::Zoom)
                zoom_at(mouse, 0.5);
            else if (tool == Tool::Polyline)
                finish_stroke();
            else
                cancel_stroke();
            return;
        }
        const Point p = sample(mouse);
        position->SetLabel(wxString::Format("X %.2f   Y %.2f mm", unscale_(p.x()), unscale_(p.y())));
        if (tool == Tool::Zoom)
            return;
        if (tool == Tool::Polyline) {
            hover.reset();
            if (bed.contains(p)) {
                if (event.LeftDown()) {
                    canvas->SetFocus();
                    pending.append(p);
                    update();
                } else if (!pending.points.empty())
                    hover = p;
            }
            canvas->Refresh();
            return;
        }
        if (event.LeftDown() && !canvas->HasCapture() && bed.contains(p)) {
            canvas->CaptureMouse();
            anchor = p;
            pending.append(p);
        } else if (canvas->HasCapture()) {
            if ((!event.LeftIsDown() && !event.LeftUp()) || !bed.contains(p)) {
                cancel_stroke();
                return;
            }
            switch (tool) {
            case Tool::Freehand:  pending.append(p); break;
            case Tool::Line:      pending = anchor == p ? Polyline() : Polyline{anchor, p}; break;
            case Tool::Rectangle: pending = Drawing::rectangle(anchor, p); break;
            case Tool::Circle:
            case Tool::Ellipse:   pending = Drawing::oval(anchor, p, tool == Tool::Circle); break;
            default: break;
            }
            if (event.LeftUp()) {
                finish_stroke();
                return;
            }
        }
        if (canvas->HasCapture())
            canvas->Refresh();
    }

    void paint_plate()
    {
        wxAutoBufferedPaintDC dc(canvas);
        dc.SetBackground(wxBrush(canvas->GetBackgroundColour()));
        dc.Clear();
        auto polygon = [&](const Polygon &shape, const wxColour &fill) {
            std::vector<wxPoint> points;
            for (const Point &p : shape.points)
                points.push_back(screen(p));
            dc.SetBrush(wxBrush(StateColor::darkModeColorFor(fill)));
            dc.DrawPolygon(int(points.size()), points.data());
        };
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#929CA4"))));
        polygon(bed, wxColour("#F1F5F7"));
        for (const auto &hull : other_objects)
            polygon(hull, wxColour("#D5DFE4"));
        for (const auto &region : exclusions)
            polygon(region.polygon, wxColour("#FFD9D2"));

        // Fade out very fine grid spacing on large-format printers.
        double grid = scale_(1.);
        while (grid * scale() < FromDIP(15))
            grid *= 2.;
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#BAC4C9")), FromDIP(2)));
        const wxSize area = canvas->GetClientSize();
        const Point lo = sample({0, area.y});
        const Point hi = sample({area.x, 0});
        for (double x = std::ceil(std::max(lo.x(), bounds.min.x()) / grid) * grid; x <= std::min(hi.x(), bounds.max.x()); x += grid)
            for (double y = std::ceil(std::max(lo.y(), bounds.min.y()) / grid) * grid; y <= std::min(hi.y(), bounds.max.y()); y += grid) {
                const Point p{coord_t(x), coord_t(y)};
                if (bed.contains(p))
                    dc.DrawPoint(screen(p));
            }
        const wxColour ink = StateColor::darkModeColorFor(wxColour("#007E73"));
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#86919A")), FromDIP(1), wxPENSTYLE_SHORT_DASH));
        for (size_t i = 1; i < strokes.size(); ++i)
            dc.DrawLine(screen(strokes[i - 1].last_point()), screen(strokes[i].first_point()));
        auto draw = [&](const Polyline &line) {
            dc.SetPen(wxPen(ink, FromDIP(2)));
            for (size_t i = 1; i < line.points.size(); ++i)
                dc.DrawLine(screen(line.points[i - 1]), screen(line.points[i]));
            dc.SetBrush(wxBrush(ink));
            dc.DrawCircle(screen(line.first_point()), FromDIP(4));
        };
        for (const auto &line : strokes)
            draw(line);
        if (tool == Tool::Edit) {
            const wxColour accent = StateColor::darkModeColorFor(wxColour("#D86821"));
            for (const Stroke &stroke : originals) {
                const Points &pts = stroke.raw.points;
                if (stroke.freehand && smoothing->GetValue() > 0) {
                    dc.SetPen(wxPen(accent, FromDIP(1), wxPENSTYLE_SHORT_DASH));
                    for (size_t i = 1; i < pts.size(); ++i)
                        dc.DrawLine(screen(pts[i - 1]), screen(pts[i]));
                }
                dc.SetPen(wxPen(ink, FromDIP(1)));
                dc.SetBrush(wxBrush(canvas->GetBackgroundColour()));
                for (const Point &p : pts)
                    dc.DrawCircle(screen(p), FromDIP(3));
            }
            if (selected) {
                dc.SetPen(wxPen(accent));
                dc.SetBrush(wxBrush(accent));
                dc.DrawCircle(screen(originals[selected->stroke].raw.points[selected->point]), FromDIP(5));
            }
        }
        if (!pending.points.empty())
            draw(pending);
        if (hover && !pending.points.empty()) {
            dc.SetPen(wxPen(ink, FromDIP(1), wxPENSTYLE_SHORT_DASH));
            dc.DrawLine(screen(pending.last_point()), screen(*hover));
        }
    }

    void paint_preview()
    {
        wxAutoBufferedPaintDC dc(preview);
        dc.SetBackground(wxBrush(preview->GetBackgroundColour()));
        dc.Clear();
        const double z = target();
        const auto plan = Drawing::plan_layers(config, z);
        if (strokes.empty() || !plan)
            return;
        const BoundingBox box = get_extents(strokes);
        const wxSize size = preview->GetClientSize();
        const double span = (double(box.size().x()) + box.size().y()) * SCALING_FACTOR;
        if (span <= 0.)
            return;
        const double factor = std::min((size.x - FromDIP(18)) / span, (size.y - FromDIP(18)) / (0.4 * span + z));
        auto project = [&](const Point &p, double level) {
            const Vec2d d = (p - box.center()).cast<double>() * SCALING_FACTOR;
            return wxPoint(size.x / 2 + int((d.x() - d.y()) * factor),
                           size.y / 2 + int((z * 0.5 - level - 0.4 * (d.x() + d.y())) * factor));
        };
        // Bound preview work for tall parts. Export still emits every layer.
        const int intervals = std::min(plan->count, 48);
        for (int i = 0; i <= intervals; ++i) {
            const double level = z * i / intervals;
            dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour(i == intervals ? "#007E73" : "#83BCB5"))));
            for (const auto &line : strokes)
                for (size_t j = 1; j < line.points.size(); ++j)
                    dc.DrawLine(project(line.points[j - 1], level), project(line.points[j], level));
        }
    }

    // Resolve the selection only for an unmodified, single-instance drawing.
    // Do not discard paint, per-layer edits or a 3D transformation on update.
    ModelObject *editable(int index) const
    {
        auto *plater = wxGetApp().plater();
        auto &objects = plater->model().objects;
        if (index < 0 || size_t(index) >= objects.size() ||
            !plater->get_partplate_list().get_curr_plate()->contain_instance(index, 0))
            return nullptr;
        ModelObject *obj = objects[index];
        if (obj->instances.size() != 1 || obj->volumes.size() != 1 || obj->has_custom_layering() ||
            obj->volumes.front()->is_any_painted() ||
            !obj->instances.front()->get_matrix().linear().isIdentity(1e-8) ||
            !obj->volumes.front()->get_matrix().linear().isIdentity(1e-8))
            return nullptr;
        return obj;
    }

    Vec2d local_center(const ModelObject &obj) const
    {
        const Vec3d origin = wxGetApp().plater()->get_partplate_list().get_curr_plate()->get_origin();
        return (obj.instances.front()->get_offset() + obj.volumes.front()->get_offset() - origin).head<2>();
    }

    void restore_selected()
    {
        const int index = wxGetApp().plater()->get_selection().get_object_idx();
        ModelObject *obj = editable(index);
        if (!obj)
            return;
        auto &data = drawings();
        auto found = data.find(obj->volumes.front()->mesh_ptr());
        if (found == data.end())
            return;
        object_index = index;
        original_mesh = found->first;
        const SavedDrawing &saved = found->second;
        originals = saved.raw;
        const Vec2d shift = local_center(*obj) - saved.center;
        for (Stroke &stroke : originals)
            stroke.raw.translate(Point::new_scale(shift));
        smoothing->SetValue(saved.smoothing);
        height->GetTextCtrl()->ChangeValue(wxString::FromDouble(saved.height, 6));
    }

    void show_plate_objects()
    {
        auto *plater = wxGetApp().plater();
        auto *plate = plater->get_partplate_list().get_curr_plate();
        const auto &objects = plater->model().objects;
        const Vec3d origin = plate->get_origin();
        for (size_t i = 0; i < objects.size(); ++i) {
            if (int(i) == object_index)
                continue;
            for (size_t j = 0; j < objects[i]->instances.size(); ++j) {
                if (!plate->contain_instance(int(i), int(j)))
                    continue;
                Polygon hull = objects[i]->convex_hull_2d(objects[i]->instances[j]->get_matrix());
                if (hull.points.size() < 3)
                    continue;
                hull.translate(Point::new_scale(-origin.x(), -origin.y()));
                other_objects.push_back(std::move(hull));
            }
        }
    }

    void place()
    {
        auto *plater = wxGetApp().plater();
        auto *plate = plater->get_partplate_list().get_curr_plate();
        if (plate->is_locked() || plater->only_gcode_mode() || plater->using_exported_file() || !plater->can_add_model() ||
            plater->is_slicing_any()) {
            show_error(this, _L("Choose an unlocked plate in Prepare before adding a drawing."));
            return;
        }
        try {
            const double width = Flow::extrusion_width("outer_wall_line_width", config);
            Polygons excluded;
            for (const auto &region : exclusions)
                excluded.push_back(region.polygon);
            // A mesh contains no travel segments. Check only its actual walls.
            for (const Polyline &stroke : strokes)
                Drawing::check_bounds(bed, excluded, {stroke}, width, false);
            TriangleMesh mesh = Drawing::plate_mesh(strokes, width, target());
            const Vec3d origin = plate->get_origin();
            mesh.translate(float(origin.x()), float(origin.y()), 0.f);
            ModelObject *obj = nullptr;
            if (object_index == -1) {
                Plater::TakeSnapshot snapshot(plater, _u8L("Add drawing to plate"));
                wxGetApp().obj_list()->load_mesh_object(mesh, _L("Drawing"), false);
                obj = plater->model().objects.back();
            } else {
                obj = editable(object_index);
                if (!obj || obj->volumes.front()->mesh_ptr() != original_mesh.lock()) {
                    show_error(this, _L("The selected drawing has changed. Reopen Drawing mode to edit it."));
                    return;
                }
                Plater::TakeSnapshot snapshot(plater, _u8L("Update drawing on plate"));
                const Vec3d location = mesh.bounding_box().center();
                mesh.translate(-float(location.x()), -float(location.y()), -float(location.z()));
                ModelVolume *volume = obj->volumes.front();
                volume->set_mesh(std::move(mesh));
                volume->set_new_unique_id();
                volume->set_offset(Vec3d::Zero());
                volume->calculate_convex_hull();
                volume->invalidate_convex_hull_2d();
                obj->instances.front()->set_offset(location);
                plater->changed_object(*obj);
                Slic3r::save_object_mesh(*obj);
            }
            drawings()[obj->volumes.front()->mesh_ptr()] = {originals, smoothing->GetValue(), target(), local_center(*obj)};
        } catch (const std::exception &e) {
            show_error(this, from_u8(e.what()));
            return;
        }
        EndModal(wxID_OK);
    }

    void save()
    {
        wxFileDialog file(this, _L("Export drawing"), wxEmptyString, "Drawing.gcode", _L("G-code files (*.gcode)|*.gcode"),
                          wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
        if (file.ShowModal() != wxID_OK)
            return;
        try {
            wxBusyCursor busy;
            Drawing::export_gcode(config, strokes, target(), into_u8(file.GetPath()));
        } catch (const std::exception &e) {
            show_error(this, from_u8(e.what()));
            return;
        }
        show_info(this, format_wxstr(_L("Drawing saved to %1%."), file.GetPath()), _L("Drawing mode"));
    }

    void on_dpi_changed(const wxRect &) override
    {
        height->Rescale();
        point_x->Rescale();
        point_y->Rescale();
        for (auto *button : tools)
            button->Rescale();
        canvas->SetMinSize(FromDIP(wxSize(370, 370)));
        preview->SetMinSize(FromDIP(wxSize(210, 145)));
        GetSizer()->SetSizeHints(this);
        Layout();
        Refresh();
    }

    void on_sys_color_changed() override
    {
        const auto background = StateColor::darkModeColorFor(wxColour("#FFFFFF"));
        SetBackgroundColour(background);
        canvas->SetBackgroundColour(background);
        preview->SetBackgroundColour(background);
        wxGetApp().UpdateDlgDarkUI(this);
        Refresh();
    }

public:
    DrawingDialog(wxWindow *parent, const DynamicPrintConfig &profile)
        : DPIDialog(parent, wxID_ANY, _L("Drawing mode"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
          config(profile), bed(get_bed_shape(profile)), bounds(bed.points), exclusions(get_bed_excluded_regions(profile))
    {
        SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
        auto *root = new wxBoxSizer(wxVERTICAL);
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        auto *column = new wxBoxSizer(wxVERTICAL);
        const int gap = FromDIP(12);
        center = bounds.center().cast<double>();
        auto *toolbar = new wxBoxSizer(wxHORIZONTAL);
        auto add_button = [&](const wxString &label) {
            auto *button = new ::Button(this, label);
            button->SetStyle(ButtonStyle::Regular, ButtonType::Window);
            toolbar->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
            return button;
        };
        for (const auto &label : {_L("Freehand"), _L("Line"), _L("Polyline"), _L("Rectangle"),
                                  _L("Circle"), _L("Ellipse"), _L("Zoom"), _L("Edit points")}) {
            const auto next = Tool(tools.size());
            auto *button = add_button(label);
            tools.push_back(button);
            button->Bind(wxEVT_BUTTON, [this, next](wxCommandEvent &) { select_tool(next); });
        }
        toolbar->AddStretchSpacer();
        add_button("-")->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { zoom_at(midpoint(), 0.5); });
        zoom_label = new wxStaticText(this, wxID_ANY, "100%", wxDefaultPosition, FromDIP(wxSize(58, -1)),
                                      wxALIGN_CENTER_HORIZONTAL | wxST_NO_AUTORESIZE);
        toolbar->Add(zoom_label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
        add_button("+")->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { zoom_at(midpoint(), 2.); });
        add_button(_L("Fit"))->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { zoom_at(midpoint(), 0.); });
        root->Add(toolbar, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);
        hint = new wxStaticText(this, wxID_ANY, _L("Drag to draw a freehand stroke."), wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE);
        root->Add(hint, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, gap);
        canvas = new wxPanel(this);
        preview = new wxPanel(this);
        for (auto *panel : {canvas, preview}) {
            panel->SetBackgroundColour(GetBackgroundColour());
            panel->SetBackgroundStyle(wxBG_STYLE_PAINT);
            panel->Bind(wxEVT_SIZE, [panel](wxSizeEvent &e) { panel->Refresh(); e.Skip(); });
        }
        canvas->SetMinSize(FromDIP(wxSize(370, 370)));
        preview->SetMinSize(FromDIP(wxSize(210, 145)));
        canvas->SetCursor(wxCursor(wxCURSOR_CROSS));
        canvas->Bind(wxEVT_PAINT, [this](wxPaintEvent &) { paint_plate(); });
        preview->Bind(wxEVT_PAINT, [this](wxPaintEvent &) { paint_preview(); });
        canvas->Bind(wxEVT_LEFT_DOWN, &DrawingDialog::record, this);
        canvas->Bind(wxEVT_MOTION, &DrawingDialog::record, this);
        canvas->Bind(wxEVT_LEFT_UP, &DrawingDialog::record, this);
        canvas->Bind(wxEVT_MIDDLE_DOWN, &DrawingDialog::record, this);
        canvas->Bind(wxEVT_MIDDLE_UP, &DrawingDialog::record, this);
        canvas->Bind(wxEVT_RIGHT_DOWN, &DrawingDialog::record, this);
        canvas->Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent &e) {
            if (e.GetWheelDelta() > 0)
                zoom_at(e.GetPosition(), std::pow(1.25, double(e.GetWheelRotation()) / e.GetWheelDelta()));
        });
        canvas->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent &) { cancel_stroke(); });
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &e) { cancel_stroke(); e.Skip(); });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &e) {
            const auto *focus = wxWindow::FindFocus();
            const bool xy = focus == point_x->GetTextCtrl() || focus == point_y->GetTextCtrl();
            const bool text = xy || focus == height->GetTextCtrl();
            const int key = e.GetKeyCode();
            const bool enter = key == WXK_RETURN || key == WXK_NUMPAD_ENTER;
            if (key == WXK_ESCAPE && (!pending.empty() || canvas->HasCapture()))
                cancel_stroke();
            else if (key == WXK_ESCAPE && selected) {
                selected.reset();
                update();
            } else if (enter && xy)
                change_point(false);
            else if (text)
                e.Skip();
            else if (tool == Tool::Polyline && !pending.empty() && enter)
                finish_stroke();
            else if (selected && (key == WXK_DELETE || key == WXK_BACK))
                change_point(true);
            else if (e.CmdDown() && (key == 'Z' || key == 'Y'))
                history(key == 'Y' || e.ShiftDown());
            else
                e.Skip();
        });

        auto *instructions = new wxStaticText(this, wxID_ANY, _L("Scroll to zoom. Drag with the middle button to pan. Dots mark starts and dashed lines show travel."));
        instructions->Wrap(FromDIP(210));
        column->Add(instructions, 0, wxBOTTOM, gap);
        auto *smooth_row = new wxBoxSizer(wxHORIZONTAL);
        smooth_row->Add(new wxStaticText(this, wxID_ANY, _L("Freehand smoothing")), 0, wxALIGN_CENTER_VERTICAL);
        smooth_row->AddStretchSpacer();
        smooth_label = new wxStaticText(this, wxID_ANY, "0%", wxDefaultPosition, FromDIP(wxSize(48, -1)),
                                        wxALIGN_RIGHT | wxST_NO_AUTORESIZE);
        smooth_row->Add(smooth_label, 0, wxALIGN_CENTER_VERTICAL);
        column->Add(smooth_row, 0, wxEXPAND);
        smoothing = new wxSlider(this, wxID_ANY, 0, 0, 100);
        smoothing->SetToolTip(_L("Adjust all freehand strokes. Set to zero to restore the original points."));
        smoothing->Bind(wxEVT_SLIDER, [this](wxCommandEvent &) { rebuild(); });
        column->Add(smoothing, 0, wxEXPAND | wxBOTTOM, gap);
        position = new wxStaticText(this, wxID_ANY, "X -    Y -", wxDefaultPosition, FromDIP(wxSize(210, -1)), wxST_NO_AUTORESIZE);
        column->Add(position, 0, wxBOTTOM, gap);
        column->Add(new wxStaticText(this, wxID_ANY, _L("Total height")), 0, wxBOTTOM, FromDIP(4));
        height = new ::TextInput(this, wxString::FromDouble(std::min(10., config.opt_float("printable_height")), 2), "mm");
        column->Add(height, 0, wxEXPAND | wxBOTTOM, gap);
        summary = new wxStaticText(this, wxID_ANY, "", wxDefaultPosition, FromDIP(wxSize(210, 65)), wxST_NO_AUTORESIZE);
        column->Add(summary, 0, wxEXPAND);
        column->Add(preview, 1, wxEXPAND);
        row->Add(canvas, 1, wxEXPAND | wxRIGHT, gap);
        row->Add(column, 0, wxEXPAND);
        root->Add(row, 1, wxEXPAND | wxALL, gap);
        auto *edit_row = new wxBoxSizer(wxHORIZONTAL);
        auto input = [&](const wxString &axis) {
            auto *field = new ::TextInput(this, "", axis, "", wxDefaultPosition, FromDIP(wxSize(114, 28)));
            edit_row->Add(field, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
            return field;
        };
        point_x = input(_L("X (mm)"));
        point_y = input(_L("Y (mm)"));
        auto edit_button = [&](const wxString &label) {
            auto *button = new ::Button(this, label);
            button->SetStyle(ButtonStyle::Regular, ButtonType::Window);
            edit_row->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
            return button;
        };
        apply_point = edit_button(_L("Apply XY"));
        remove_point = edit_button(_L("Delete point"));
        remove_stroke = edit_button(_L("Delete stroke"));
        apply_point->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { change_point(false); });
        remove_point->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { change_point(true); });
        remove_stroke->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (!selected || before_drag)
                return;
            remember();
            originals.erase(originals.begin() + selected->stroke);
            selected.reset();
            rebuild();
        });
        root->Add(edit_row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, gap);

        restore_selected();
        show_plate_objects();
        auto *note = new wxStaticText(this, wxID_ANY, _L("Slice Plate plans the model's walls. Export G-code preserves stroke order for this drawing only."));
        note->Wrap(FromDIP(760));
        root->Add(note, 0, wxLEFT | wxRIGHT, gap);
        const wxString action = object_index < 0 ? L("Add to plate") : L("Update on plate");
        buttons = new DialogButtons(this, {L("Undo"), L("Redo"), L("Close stroke"), L("Clear"), L("Export G-code"), action, "Cancel"},
                                    _L(action), 4);
        buttons->GetButtonFromIndex(0)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { history(false); });
        buttons->GetButtonFromIndex(1)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { history(true); });
        buttons->GetButtonFromIndex(2)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (tool == Tool::Polyline && !pending.empty())
                finish_stroke();
            if (!originals.empty()) {
                remember();
                const size_t index = selected ? selected->stroke : originals.size() - 1;
                auto &line = originals[index].raw;
                const Point start = line.first_point();
                line.append(start);
                strokes[index] = processed(originals[index]);
                update();
            }
        });
        buttons->GetButtonFromIndex(3)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (!originals.empty())
                remember();
            selected.reset();
            originals.clear();
            strokes.clear();
            cancel_stroke();
        });
        buttons->GetButtonFromIndex(4)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (tool == Tool::Polyline)
                finish_stroke();
            if (!strokes.empty())
                save();
        });
        buttons->GetButtonFromIndex(5)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (tool == Tool::Polyline)
                finish_stroke();
            if (!strokes.empty())
                place();
        });
        buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { cancel_stroke(); EndModal(wxID_CANCEL); });
        height->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent &e) { update(); e.Skip(); });
        root->Add(buttons, 0, wxEXPAND);
        rebuild();
        select_tool(object_index < 0 ? Tool::Freehand : Tool::Edit);
        SetSizerAndFit(root);
        wxGetApp().UpdateDlgDarkUI(this);
        CentreOnParent();
    }
};

} // namespace

void show_drawing_dialog(wxWindow *parent)
{
    const auto config = wxGetApp().preset_bundle->full_config_secure();
    const auto bed = get_bed_shape(config);
    if (bed.size() < 3 || BoundingBox(bed).size().minCoeff() <= 0 || config.opt_bool("belt_printer") ||
        config.option<ConfigOptionFloats>("nozzle_diameter")->size() != 1) {
        show_error(parent, _L("Drawing mode needs a valid bed and a single nozzle on a non-belt printer."));
        return;
    }
    if (DrawingDialog(parent, config).ShowModal() == wxID_OK && wxGetApp().mainframe)
        wxGetApp().mainframe->select_tab(TAB_ID_PREPARE);
}

} // namespace Slic3r::GUI
