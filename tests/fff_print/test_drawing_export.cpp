#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Format/ProjectStrategy.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Semver.hpp"
#include <catch2/catch_message.hpp>
#include "libslic3r/Drawing.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/libslic3r.h"
#include "test_utils.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <array>
#include <cstddef>
#include <stdexcept>
#include <vector>

using namespace Slic3r;

TEST_CASE("Drawing G-code repeats directed moves at the planned Z without joining strokes", "[Drawing][GCode]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"},
                                   {"min_layer_height", "0.08"}, {"max_layer_height", "0.3"},
                                   {"nozzle_diameter", "0.4"}, {"printable_height", "100"},
                                   {"printable_area", "0x0,200x0,200x200,0x200"},
                                   {"gcode_flavor", "marlin"}, {"use_relative_e_distances", "1"},
                                   {"before_layer_change_gcode", "G92 E0"}, {"layer_change_gcode", ""},
                                   {"machine_start_gcode", ""}, {"machine_end_gcode", ""},
                                   {"wipe", "0"}, {"retraction_length", "0"}, {"skirt_loops", "2"}, {"wall_loops", "3"}});
    Polylines strokes{{Point::new_scale(60, 20), Point::new_scale(30, 20), Point::new_scale(30, 40)},
                      {Point::new_scale(80, 70), Point::new_scale(70, 60)}};
    const bool include_curves = GENERATE(false, true);
    if (include_curves) {
        strokes.front() = Drawing::smooth_freehand(strokes.front(), 100);
        REQUIRE(strokes.front().points.size() > 3);
        strokes.push_back(Drawing::oval(Point::new_scale(100, 80), Point::new_scale(110, 80), true));
    }
    ScopedTemporaryFile file(".gcode");
    Drawing::export_gcode(config, strokes, 0.64, file.string());
    CHECK(config.opt_int("skirt_loops") == 2);
    CHECK(config.opt_int("wall_loops") == 3);

    using Move = std::array<double, 5>;
    std::vector<Move> actual;
    GCodeReader reader;
    reader.apply_config(config);
    const bool read = reader.parse_file(file.string(), [&](GCodeReader &r, const GCodeReader::GCodeLine &line) {
        if (line.extruding(r) && line.dist_XY(r) > 0.)
            actual.push_back({r.x(), r.y(), line.new_X(r), line.new_Y(r), line.new_Z(r)});
    });
    REQUIRE(read);
    std::vector<Move> expected;
    for (const double z : {0.2, 0.42, 0.64}) {
        for (const Polyline &line : strokes)
            for (size_t i = 1; i < line.points.size(); ++i) {
                const Point &a = line.points[i - 1], &b = line.points[i];
                expected.push_back({unscale_(a.x()), unscale_(a.y()), unscale_(b.x()), unscale_(b.y()), z});
            }
    }
    REQUIRE(actual.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i)
        for (size_t j = 0; j < expected[i].size(); ++j)
            CHECK_THAT(actual[i][j], Catch::Matchers::WithinAbs(expected[i][j], 0.001));
}

TEST_CASE("A drawing becomes a raised wall on the plate with an open center and no travel material", "[Drawing]")
{
    const auto p = [](double x, double y) { return Point::new_scale(x, y); };
    const Polylines paths{Drawing::rectangle(p(-20,10), p(0,20)), {p(10,10), p(20,10)}};
    auto mesh = Drawing::plate_mesh(paths, 1., 7.5);
    REQUIRE(!mesh.empty());
    CHECK(mesh.stats().manifold());
    const auto box = mesh.bounding_box();
    CHECK_THAT(box.min.x(), Catch::Matchers::WithinAbs(-20.5, 0.02));
    CHECK_THAT(box.max.x(), Catch::Matchers::WithinAbs(20.5, 0.02));
    CHECK_THAT(box.min.z(), Catch::Matchers::WithinAbs(0., 0.001));
    CHECK_THAT(box.max.z(), Catch::Matchers::WithinAbs(7.5, 0.001));
    // 60 mm of rectangular wall, 10 mm of line, rounded corners and caps.
    CHECK_THAT(mesh.volume(), Catch::Matchers::WithinAbs(70.57 * 7.5, 1.));
    CHECK_THROWS_AS(Drawing::plate_mesh(paths, 0., 7.5), std::invalid_argument);
}

TEST_CASE("Slice Plate keeps drawn moves after a 3MF round trip and translation", "[Drawing][GCode]")
{
    const auto p = [](double x, double y) { return Point::new_scale(x,y); };
    Drawing::Recipe recipe{{{{p(60,20),p(30,20),p(30,40)},true}, {{p(80,70),p(70,60)},false},
                            {Drawing::rectangle(p(90,50),p(100,60)),false}}, 75, 0.6};
    const Polylines expected = recipe.paths();
    auto mesh = Drawing::plate_mesh(expected, 0.45, recipe.height);
    const Vec3d center = mesh.bounding_box().center();
    ScopedTemporaryDir backup("drawing_source"), restored("drawing_loaded");
    ScopedTemporaryFile archive(".3mf"), file(".gcode");
    Model model;
    model.set_backup_path(backup.string());
    ModelObject *obj = model.add_object();
    obj->name = "Sketch";
    obj->add_volume(std::move(mesh));
    obj->center_around_origin();
    obj->add_instance()->set_offset(center);
    obj->ensure_on_bed();
    Drawing::store_recipe(*obj->volumes.front(), recipe, center.head<2>());
    DynamicPrintConfig cfg;
    StoreParams sp;
    const std::string name = archive.string();
    sp.path = name.c_str();
    sp.model = &model;
    sp.config = &cfg;
    sp.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence;
    REQUIRE(store_bbs_3mf(sp));

    Model loaded;
    loaded.set_backup_path(restored.string());
    ConfigSubstitutionContext ctxt{ForwardCompatibilitySubstitutionRule::Enable};
    PlateDataPtrs plates;
    std::vector<Preset*> presets;
    bool bbl = false, orca = false;
    Semver version;
    REQUIRE(load_bbs_3mf(name.c_str(), &cfg, &ctxt, &loaded, &plates, &presets, &bbl, &orca, &version,
                         nullptr, LoadStrategy::LoadModel | LoadStrategy::LoadConfig));
    release_PlateData_list(plates);
    REQUIRE(loaded.objects.size() == 1);
    auto *copy = loaded.objects.front();
    REQUIRE(copy->volumes.size() == 1);
    REQUIRE(copy->instances.size() == 1);
    const auto saved = Drawing::load_recipe(*copy->volumes.front());
    REQUIRE(saved);
    CHECK(saved->smoothing == 75);
    CHECK(saved->height == recipe.height);
    REQUIRE(saved->raw.size() == recipe.raw.size());
    for (size_t i = 0; i < recipe.raw.size(); ++i) {
        CHECK(saved->raw[i].raw.points == recipe.raw[i].raw.points);
        CHECK(saved->raw[i].freehand == recipe.raw[i].freehand);
    }
    auto *instance = copy->instances.front();
    instance->set_offset(instance->get_offset() + Vec3d(5,7,0));
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"layer_height","0.2"},{"initial_layer_print_height","0.2"},
        {"gcode_flavor","marlin"},{"use_relative_e_distances","1"},{"before_layer_change_gcode","G92 E0"},
        {"machine_start_gcode",""},{"machine_end_gcode",""},{"skirt_loops","0"},{"brim_type","no_brim"},
        {"printable_area","0x0,200x0,200x200,0x200"},{"wipe","0"},{"retraction_length","0"}});
    Print print;
    print.set_status_silent();
    print.apply(loaded,config);
    const auto error = print.validate();
    INFO(error.string);
    REQUIRE(error.string.empty());
    print.process();
    print.export_gcode(file.string(), nullptr, nullptr);
    GCodeReader reader;
    reader.apply_config(config);
    using Move = std::array<double,5>;
    std::vector<Move> actual, planned;
    REQUIRE(reader.parse_file(file.string(), [&](GCodeReader &r, const GCodeReader::GCodeLine &line) {
        if (line.extruding(r) && line.dist_XY(r) > 0.)
            actual.push_back({r.x(), r.y(), line.new_X(r), line.new_Y(r), line.new_Z(r)});
    }));
    for (double z : {0.2,0.4,0.6})
        for (const auto &line : expected)
            for (size_t i = 1; i < line.size(); ++i) {
                const auto &a = line.points[i-1], &b = line.points[i];
                planned.push_back({unscale_(a.x())+5,unscale_(a.y())+7,unscale_(b.x())+5,unscale_(b.y())+7,z});
            }
    REQUIRE(actual.size() == planned.size());
    for (size_t i=0; i<planned.size(); ++i)
        for (size_t j=0; j<5; ++j)
            CHECK_THAT(actual[i][j], Catch::Matchers::WithinAbs(planned[i][j], 0.002));
}
