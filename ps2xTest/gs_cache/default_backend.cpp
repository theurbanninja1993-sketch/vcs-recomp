// What the GS frontend takes from the rest of the runtime. These tests use the
// CPU rasterizer and send nothing through VIF1.
#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_cpu_backend.h"

std::unique_ptr<GSRasterBackend> gsMakeDefaultBackend()
{
    return std::make_unique<GSCpuBackend>();
}

uint64_t ps2Vif1StreamCommitted()
{
    return 0u;
}

uint64_t ps2Vif1StreamPosition()
{
    return 0u;
}
