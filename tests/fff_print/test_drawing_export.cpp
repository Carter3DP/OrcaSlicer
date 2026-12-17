#include "libslic3r/Drawing.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "test_utils.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <array>
#include <cstddef>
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
    const Polylines strokes{{Point::new_scale(60, 20), Point::new_scale(30, 20), Point::new_scale(30, 40)},
                            {Point::new_scale(80, 70), Point::new_scale(70, 60)}};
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
        expected.push_back({60, 20, 30, 20, z});
        expected.push_back({30, 20, 30, 40, z});
        expected.push_back({80, 70, 70, 60, z});
    }
    REQUIRE(actual.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i)
        for (size_t j = 0; j < expected[i].size(); ++j)
            CHECK_THAT(actual[i][j], Catch::Matchers::WithinAbs(expected[i][j], 0.001));
}
