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
#include <wx/stattext.h>
#include <wx/string.h>
#include <wx/textctrl.h>
#include <wx/window.h>

#include <algorithm>
#include <cmath>
#include <exception>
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
    Polylines strokes;
    Polyline pending;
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
        return std::max(1e-12, std::min(double(area.x - FromDIP(28)) / bounds.size().x(),
                                       double(area.y - FromDIP(28)) / bounds.size().y()));
    }

    wxPoint screen(const Point &p) const
    {
        const wxSize area = canvas->GetClientSize();
        const Point delta = p - bounds.center();
        return {area.x / 2 + int(std::round(delta.x() * scale())), area.y / 2 - int(std::round(delta.y() * scale()))};
    }

    Point sample(const wxPoint &p) const
    {
        const wxSize area = canvas->GetClientSize();
        return bounds.center() + Point(coord_t(std::round((p.x - area.x / 2) / scale())),
                                       coord_t(std::round((area.y / 2 - p.y) / scale())));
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
        buttons->GetButtonFromIndex(0)->Enable(!strokes.empty());
        buttons->GetButtonFromIndex(1)->Enable(!strokes.empty() && strokes.back().points.size() > 2 &&
                                              strokes.back().first_point() != strokes.back().last_point());
        buttons->GetButtonFromIndex(2)->Enable(!strokes.empty());
        buttons->GetButtonFromIndex(3)->Enable(!strokes.empty() && plan.has_value());
        canvas->Refresh();
        preview->Refresh();
    }

    void cancel_stroke()
    {
        pending.points.clear();
        if (canvas->HasCapture())
            canvas->ReleaseMouse();
        canvas->Refresh();
    }

    void record(wxMouseEvent &event)
    {
        const Point p = sample(event.GetPosition());
        position->SetLabel(wxString::Format("X %.2f   Y %.2f mm", unscale_(p.x()), unscale_(p.y())));
        if (event.LeftDown() && pending.points.empty() && bed.contains(p)) {
            if (!canvas->HasCapture())
                canvas->CaptureMouse();
            pending.points.push_back(p);
        } else if (!pending.points.empty()) {
            if ((!event.LeftIsDown() && !event.LeftUp()) || !bed.contains(p)) {
                cancel_stroke();
                return;
            }
            if (pending.last_point() != p)
                pending.points.push_back(p);
            if (event.LeftUp()) {
                if (pending.points.size() > 1)
                    strokes.push_back(std::move(pending));
                cancel_stroke();
                update();
            }
        }
        if (!pending.points.empty())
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
        double grid = scale_(10.);
        while (grid * scale() < FromDIP(15))
            grid *= 2.;
        dc.SetPen(wxPen(StateColor::darkModeColorFor(wxColour("#BAC4C9")), FromDIP(2)));
        for (double x = std::ceil(bounds.min.x() / grid) * grid; x <= bounds.max.x(); x += grid)
            for (double y = std::ceil(bounds.min.y() / grid) * grid; y <= bounds.max.y(); y += grid) {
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
        canvas->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent &) { pending.points.clear(); canvas->Refresh(); });
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &e) { cancel_stroke(); e.Skip(); });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent &e) {
            if (e.GetKeyCode() == WXK_ESCAPE && !pending.points.empty())
                cancel_stroke();
            else
                e.Skip();
        });

        auto *instructions = new wxStaticText(this, wxID_ANY, _L("Drag to draw on the plate. Dots mark starts. Dashed lines show travel. Strokes repeat in order on every layer."));
        instructions->Wrap(FromDIP(210));
        column->Add(instructions, 0, wxBOTTOM, gap);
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
            if (!strokes.empty())
                strokes.pop_back();
            update();
        });
        buttons->GetButtonFromIndex(1)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            if (strokes.empty())
                return;
            auto &line = strokes.back();
            line.points.push_back(line.first_point());
            update();
        });
        buttons->GetButtonFromIndex(2)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { strokes.clear(); update(); });
        buttons->GetButtonFromIndex(3)->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { save(); });
        buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { cancel_stroke(); EndModal(wxID_CANCEL); });
        height->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent &e) { update(); e.Skip(); });
        root->Add(buttons, 0, wxEXPAND);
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
