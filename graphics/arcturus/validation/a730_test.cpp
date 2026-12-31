// The hardware transport is not available on the host. Exercise its target
// selection and compile the same AIR as the on-device sysmem test.
#include "arcturus-engine/a6xx.hpp"
#include "arcturus-engine/arcturus_engine.h"
#include "fixtures/fill_id_bc.hpp"
#include "fixtures/tri_color_vs_bc.hpp"
#include "fixtures/tri_color_fs_bc.hpp"
#include "fixtures/tri_tex_fs_bc.hpp"
#include "test.hpp"
#include <cstring>

using namespace arcturus::engine;

TEST(a730_selects_only_supported_revisions_and_compiles_air) {
    CHECK(arcturus_engine_chip_known(0x07030002));
    CHECK(!arcturus_engine_chip_known(0x07030003));
    CHECK(!arcturus_engine_chip_known(0x43050a01));
    CHECK(!a6xx::selectChip(0x07030003));
    CHECK(a6xx::selectChip(0x07030002));
    CHECK(a6xx::selectChip(0x07030002));
    CHECK(!a6xx::selectChip(a6xx::kChipId));
    CHECK(a6xx::isA7xx());
    CHECK(std::strcmp(arcturus_engine_gpu_name(), "Adreno 730v3") == 0);
    CHECK(!arcturus_engine_supports_gmem());
    CHECK(!arcturus_engine_supports_ubwc());
    CHECK_EQ(a6xx::rbCcuCntlStaticA7xx(), 0x68u);
    CHECK_EQ(a6xx::rbCcuCntl2SysmemA730(), 0x80000000u);
    if (arcturus_engine_has_compiler()) {
        using namespace kernels;
        auto kernel = arcturus_engine_kernel_compile_bitcode(fill_id_bc, fill_id_bc_size);
        CHECK(kernel != nullptr);
        arcturus_engine_kernel_free(kernel);
        for (bool sample : {false, true}) {
            auto program = arcturus_engine_program_new_bitcode(tri_color_vs_bc, tri_color_vs_bc_size,
                sample ? tri_tex_fs_bc : tri_color_fs_bc, sample ? tri_tex_fs_bc_size : tri_color_fs_bc_size, 80);
            CHECK(program != nullptr);
            arcturus_engine_program_free(program);
        }
    }
    // Other tests in this process use the original A635 fixtures.
    a6xx::selectedChip.store(0);
    CHECK(arcturus_engine_supports_gmem());
    CHECK(arcturus_engine_supports_ubwc());
}
