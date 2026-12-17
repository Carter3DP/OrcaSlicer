#include "DrawingDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "GUI_Utils.hpp"
#include "I18N.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/TextInput.hpp"
#include "format.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Drawing.hpp"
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
#include <exception>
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
    enum class Tool { Freehand, Line, Polyline, Rectangle, Circle, Ellipse, Zoom };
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
    std::vector<Stroke> originals;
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
        const bool editing = tool == Tool::Polyline && !pending.points.empty();
        buttons->GetButtonFromIndex(0)->Enable(editing || !strokes.empty());
        const Polyline *last = editing ? &pending : (originals.empty() ? nullptr : &originals.back().raw);
        buttons->GetButtonFromIndex(1)->Enable(last && last->points.size() > 2 && last->first_point() != last->last_point());
        buttons->GetButtonFromIndex(2)->Enable(editing || !strokes.empty());
        buttons->GetButtonFromIndex(3)->Enable((!strokes.empty() || pending.points.size() > 1) && plan.has_value());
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
        for (size_t i = 0; i < originals.size(); ++i)
            if (originals[i].freehand)
                strokes[i] = processed(originals[i]);
        update();
    }

    void release()
    {
        panning = false;
        if (canvas->HasCapture())
            canvas->ReleaseMouse();
    }

    void cancel_stroke()
    {
        pending = Polyline();
        hover.reset();
        release();
        update();
    }

    void finish_stroke()
    {
        if (pending.points.size() > 1) {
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
        case Tool::Zoom:      hint->SetLabel(_L("Click to zoom in, right-click to zoom out, or drag to pan.")); break;
        }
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
                                  _L("Circle"), _L("Ellipse"), _L("Zoom")}) {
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
            if (e.GetKeyCode() == WXK_ESCAPE && (!pending.points.empty() || canvas->HasCapture()))
                cancel_stroke();
            else if (tool == Tool::Polyline && !pending.points.empty() && wxWindow::FindFocus() != height->GetTextCtrl() &&
                     (e.GetKeyCode() == WXK_RETURN || e.GetKeyCode() == WXK_NUMPAD_ENTER))
                finish_stroke();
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
        auto *note = new wxStaticText(this, wxID_ANY, _L("Exports only this drawing with filament 1. Your current plate stays unchanged."));
        note->Wrap(FromDIP(585));
        root->Add(note, 0, wxLEFT | wxRIGHT, gap);
        buttons = new DialogButtons(this, {L("Undo stroke"), L("Close stroke"), L("Clear"), L("Export G-code"), "Cancel"},
                                    _L("Export G-code"), 3);
        buttons->GetButtonFromIndex(0)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (tool == Tool::Polyline && !pending.points.empty()) {
                pending.points.pop_back();
                hover.reset();
                update();
            } else if (!originals.empty()) {
                originals.pop_back();
                strokes.pop_back();
                update();
            }
        });
        buttons->GetButtonFromIndex(1)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (tool == Tool::Polyline && !pending.points.empty())
                finish_stroke();
            if (!originals.empty()) {
                auto &line = originals.back().raw;
                const Point start = line.first_point();
                line.append(start);
                strokes.back() = processed(originals.back());
                update();
            }
        });
        buttons->GetButtonFromIndex(2)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            originals.clear();
            strokes.clear();
            cancel_stroke();
        });
        buttons->GetButtonFromIndex(3)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (tool == Tool::Polyline)
                finish_stroke();
            if (!strokes.empty())
                save();
        });
        buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { cancel_stroke(); EndModal(wxID_CANCEL); });
        height->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent &e) { update(); e.Skip(); });
        root->Add(buttons, 0, wxEXPAND);
        select_tool(Tool::Freehand);
        SetSizerAndFit(root);
        update();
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
    DrawingDialog(parent, config).ShowModal();
}

} // namespace Slic3r::GUI
