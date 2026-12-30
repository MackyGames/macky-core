#include "macky/d3d12/graphics_step.hpp"

#include "macky/d3d12/d3d12_device.hpp"
#include "macky/d3d12/dxil_translator.hpp"
#include "macky/prepare.hpp"
#include "macky/shader_prep.hpp"

#include <atomic>
#include <filesystem>

namespace macky::d3d12 {

steps::Step ConverterStep() {
    steps::Step step;
    step.name = "converter";
    step.present = [] { return CreateMetalShaderConverterTranslator("")->Available(); };
    step.run = [present = step.present](const steps::Report&) {
        return present() ? steps::StepEnd::Ok() : steps::StepEnd::Fail("converter_missing");
    };
    return step;
}

steps::Step GraphicsStep(GraphicsStepOptions o) {
    const std::string list_path = o.cache_dir + "/pso_user_d3d12.tsv", archive = o.cache_dir + "/pso_archive_d3d12";
    steps::Step step;
    step.name = "graphics";
    step.key = [o] {
        const std::string from = o.sources_key ? o.sources_key() : "-";
        // The converter by its build, never by its date; the system because it throws compiled pipelines away.
        const std::string converter = CreateMetalShaderConverterTranslator("")->Identity();
        const std::string seed = o.seed_list.empty() ? "-" : prepare::Sha256FileHex(o.seed_list);
        return from.empty() ? "" : from.substr(0, 32) + " " + prepare::Sha256Hex(converter + "\n" + prep::OsBuild() + "\n" + seed).substr(0, 32);
    };
    step.present = [archive] {
        std::error_code ec;
        return std::filesystem::exists(archive, ec);
    };
    step.run = [o, list_path, archive](const steps::Report& report) {
        auto translator = CreateMetalShaderConverterTranslator(o.cache_dir);
        if (!translator->Available()) return steps::StepEnd::Fail("converter_missing");
        auto device = D3D12Device::Create();
        if (!device) return steps::StepEnd::Fail("graphics_unavailable");
        const DxilSourceStore store(o.cache_dir + "/dxil_src");
        std::string error;
        if (o.sources && !o.sources(store, &error))
            return steps::StopRequested() ? steps::StepEnd::Stop() : steps::StepEnd::Fail("source_missing", error);
        const auto guard = OpenD3D12CompileGuard(o.cache_dir, translator->Identity());
        translator->SetCompileGuard(guard);
        auto& compiler = device->Gpu().Compiler();
        compiler.SetCompileGuard(guard);
        std::error_code ec;
        std::filesystem::create_directories(archive, ec);
        compiler.OpenArchiveStore(archive, "d3d12 1 | " + translator->Identity());
        D3D12PsoList list;
        list.Open(list_path, o.seed_list);
        std::atomic<uint32_t> taken{0};
        const auto st = PrepareD3D12Pipelines(
            *device, *translator, list, store, 0,
            [&](uint32_t, uint32_t total) { report(std::min(taken.fetch_add(1), total), total, ""); }, steps::StopRequested);
        if (st.stopped) return steps::StepEnd::Stop();
        return steps::StepEnd::Ok(st.Failed() ? "failed=" + std::to_string(st.Failed()) : "");
    };
    return step;
}

} // namespace macky::d3d12
