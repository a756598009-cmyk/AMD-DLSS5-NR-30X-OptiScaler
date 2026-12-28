// isadump: the AMD driver's own machine code for compute SPIR-V on the installed GPU.
//
//   isadump [--gpu <name part>] [--list] [--wave 32|64|0] [--out DIR] <file.spv>...
//
// VK_AMD_shader_info returns the disassembly and register statistics of each pipeline, made as the mochizuki runtime
// makes them: 32-lane subgroups required, no robust buffer access, the descriptor set and push block read from the
// SPIR-V. Without --gpu it takes the discrete AMD GPU. Writes <DIR>/<spv>.isa (statistics on its first line) and
// prints one line per pipeline.
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <string>
#include <vector>

#define VKINST(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkDestroyInstance)
#define VKDEV(X) X(vkDestroyDevice) X(vkCreateDescriptorSetLayout) X(vkCreatePipelineLayout) X(vkCreateShaderModule) \
    X(vkCreateComputePipelines) X(vkGetShaderInfoAMD) X(vkDestroyPipeline) X(vkDestroyShaderModule) \
    X(vkDestroyPipelineLayout) X(vkDestroyDescriptorSetLayout)
#define DECL(f) static PFN_##f f;
VKINST(DECL) VKDEV(DECL)

static std::vector<uint32_t> read_spv(const std::string& p) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f) return {};
    std::vector<uint32_t> w(size_t(f.tellg()) / 4);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(w.data()), std::streamsize(w.size() * 4));
    return w;
}

struct Reflect {
    std::map<uint32_t, VkDescriptorType> bindings;   // set 0 only: the runtime uses one set
    uint32_t push_bytes = 0;
};

static Reflect reflect(const std::vector<uint32_t>& w) {
    std::map<uint32_t, uint32_t> binding, set, arraystride, ptr_class, ptr_type, var_type, var_class;
    std::map<uint32_t, std::vector<uint32_t>> struct_members, member_offset;
    std::map<uint32_t, std::vector<uint32_t>> types;   // id -> opcode, operands
    std::map<uint32_t, uint32_t> consts;
    std::map<uint32_t, bool> buffer_block;
    for (size_t i = 5; i < w.size();) {
        const uint32_t op = w[i] & 0xffff, n = w[i] >> 16;
        if (!n) break;
        const uint32_t* a = &w[i + 1];
        switch (op) {
        case 71:   // OpDecorate
            if (a[1] == 33) binding[a[0]] = a[2];
            else if (a[1] == 34) set[a[0]] = a[2];
            else if (a[1] == 6) arraystride[a[0]] = a[2];
            else if (a[1] == 3) buffer_block[a[0]] = true;
            break;
        case 72:   // OpMemberDecorate
            if (a[2] == 35) {
                auto& v = member_offset[a[0]];
                if (v.size() <= a[1]) v.resize(a[1] + 1);
                v[a[1]] = a[3];
            }
            break;
        case 32: ptr_class[a[0]] = a[1]; ptr_type[a[0]] = a[2]; break;                 // OpTypePointer
        case 59: var_type[a[1]] = a[0]; var_class[a[1]] = a[2]; break;                 // OpVariable
        case 43: consts[a[1]] = a[2]; break;                                            // OpConstant
        case 30: struct_members[a[0]].assign(a + 1, a + n - 1); types[a[0]] = {op}; break;
        case 21: case 22: case 23: case 25: case 27: case 28: case 29: case 20:       // int float vec image sampledimage array rtarray bool
            types[a[0]].assign(a, a + n - 1);
            types[a[0]].insert(types[a[0]].begin(), op);
            break;
        }
        i += n;
    }
    std::function<uint32_t(uint32_t)> size_of;
    size_of = [&](uint32_t t) -> uint32_t {
        const auto& ty = types[t];
        if (ty.empty()) return 4;
        switch (ty[0]) {
        case 21: case 22: return ty[2] / 8;
        case 23: return ty[3] * size_of(ty[2]);
        case 28: return consts[ty[3]] * (arraystride.count(t) ? arraystride[t] : size_of(ty[2]));
        case 30: {
            const auto& m = struct_members[t];
            const auto& o = member_offset[t];
            uint32_t end = 0;
            for (size_t k = 0; k < m.size(); ++k) end = std::max(end, (k < o.size() ? o[k] : 0) + size_of(m[k]));
            return end;
        }
        }
        return 4;
    };
    Reflect r;
    for (const auto& [var, ptr] : var_type) {
        const uint32_t cls = var_class[var];
        uint32_t t = ptr_type[ptr];
        if (cls == 9) { r.push_bytes = std::max(r.push_bytes, size_of(t)); continue; }   // PushConstant
        if (!binding.count(var) || (set.count(var) && set[var] != 0)) continue;
        while (types[t].size() && (types[t][0] == 28 || types[t][0] == 29)) t = types[t][2];
        VkDescriptorType d = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (cls == 0) {                                            // UniformConstant
            const auto& ty = types[t];
            if (ty.size() && ty[0] == 27) d = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            else if (ty.size() && ty[0] == 25) d = ty[7] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        } else if (cls == 2 && !buffer_block[t]) d = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        r.bindings[binding[var]] = d;
    }
    r.push_bytes = (r.push_bytes + 3) & ~3u;
    return r;
}

int main(int argc, char** argv) {
    std::string gpu, out = ".";
    bool list = false;
    uint32_t wave = 32;
    std::vector<std::string> files;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--gpu" && i + 1 < argc) gpu = argv[++i];
        else if (a == "--out" && i + 1 < argc) out = argv[++i];
        else if (a == "--wave" && i + 1 < argc) wave = uint32_t(std::atoi(argv[++i]));
        else if (a == "--list") list = true;
        else files.push_back(a);
    }
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    auto gipa = vk ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(vk, "vkGetInstanceProcAddr")) : nullptr;
    if (!gipa) { std::fprintf(stderr, "no Vulkan loader\n"); return 1; }
    auto create_instance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    VkInstance inst;
    if (!create_instance || create_instance(&ici, nullptr, &inst) != VK_SUCCESS) {
        std::fprintf(stderr, "no Vulkan instance\n");
        return 1;
    }
#define LOADI(f) f = reinterpret_cast<PFN_##f>(gipa(inst, #f));
    VKINST(LOADI)
    uint32_t np = 0;
    vkEnumeratePhysicalDevices(inst, &np, nullptr);
    std::vector<VkPhysicalDevice> pds(np);
    vkEnumeratePhysicalDevices(inst, &np, pds.data());
    // The AMD device named by --gpu, else the discrete AMD one, else any AMD one.
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties chosen{};
    for (int pass = 0; pass < 2 && !pd; ++pass)
        for (auto p : pds) {
            VkPhysicalDeviceProperties pr{};
            vkGetPhysicalDeviceProperties(p, &pr);
            if (list && pass == 0)
                std::printf("%s | %04x:%04x | type %d | driver %08x\n", pr.deviceName, pr.vendorID, pr.deviceID,
                            int(pr.deviceType), pr.driverVersion);
            const bool want = pr.vendorID == 0x1002 && (gpu.empty() ? (pass == 1 || pr.deviceType ==
                              VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) : std::strstr(pr.deviceName, gpu.c_str()) != nullptr);
            if (!pd && want) { pd = p; chosen = pr; }
        }
    if (list) return 0;
    if (!pd) { std::fprintf(stderr, "no AMD device matching \"%s\" (try --list)\n", gpu.c_str()); return 1; }
    std::printf("# %s | %04x | driver %08x\n", chosen.deviceName, chosen.deviceID, chosen.driverVersion);

    VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wml{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR};
    VkPhysicalDevicePipelineRobustnessFeaturesEXT prf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> have(ne);
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &ne, have.data());
    auto has = [&](const char* e) {
        for (const auto& h : have) if (!std::strcmp(h.extensionName, e)) return true;
        return false;
    };
    if (!has(VK_AMD_SHADER_INFO_EXTENSION_NAME)) { std::fprintf(stderr, "the driver has no VK_AMD_shader_info\n"); return 1; }
    std::vector<const char*> ext{VK_AMD_SHADER_INFO_EXTENSION_NAME};
    void** tail = &f13.pNext;
    feat.pNext = &f11; f11.pNext = &f12; f12.pNext = &f13;
    if (has(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) { ext.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME); *tail = &coop; tail = &coop.pNext; }
    if (has(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME)) {
        ext.push_back(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME); *tail = &wml; tail = &wml.pNext;
    }
    const bool robust_ext = has(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME);
    if (robust_ext) { ext.push_back(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME); *tail = &prf; tail = &prf.pNext; }
    vkGetPhysicalDeviceFeatures2(pd, &feat);   // enable everything the device has
    f12.bufferDeviceAddressCaptureReplay = f12.bufferDeviceAddressMultiDevice = VK_FALSE;

    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf.data());
    uint32_t family = 0;
    while (family + 1 < nq && !(qf[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.pNext = &feat; di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = uint32_t(ext.size()); di.ppEnabledExtensionNames = ext.data();
    VkDevice dev;
    if (VkResult r = vkCreateDevice(pd, &di, nullptr, &dev); r != VK_SUCCESS) {
        std::fprintf(stderr, "vkCreateDevice failed (%d)\n", int(r));
        return 1;
    }
#define LOADD(f) f = reinterpret_cast<PFN_##f>(vkGetDeviceProcAddr(dev, #f)); \
    if (!f) { std::fprintf(stderr, "driver lacks %s\n", #f); return 1; }
    VKDEV(LOADD)

    int failed = 0;
    for (const auto& path : files) {
        const auto code = read_spv(path);
        const std::string name = path.substr(path.find_last_of("/\\") + 1);
        if (code.size() < 5) { std::printf("%s: unreadable\n", name.c_str()); ++failed; continue; }
        const Reflect rf = reflect(code);
        std::vector<VkDescriptorSetLayoutBinding> lb;
        for (const auto& [b, t] : rf.bindings) lb.push_back({b, t, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = uint32_t(lb.size()); li.pBindings = lb.data();
        VkDescriptorSetLayout dsl;
        vkCreateDescriptorSetLayout(dev, &li, nullptr, &dsl);
        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, rf.push_bytes};
        VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1; pli.pSetLayouts = &dsl;
        pli.pushConstantRangeCount = rf.push_bytes ? 1 : 0; pli.pPushConstantRanges = &pcr;
        VkPipelineLayout pl;
        vkCreatePipelineLayout(dev, &pli, nullptr, &pl);
        VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smi.codeSize = code.size() * 4; smi.pCode = code.data();
        VkShaderModule sm;
        vkCreateShaderModule(dev, &smi, nullptr, &sm);
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo req{
            VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO};
        req.requiredSubgroupSize = wave;
        VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpi.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        if (wave) cpi.stage.pNext = &req;
        cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT; cpi.stage.module = sm; cpi.stage.pName = "main";
        cpi.layout = pl;
        VkPipelineRobustnessCreateInfoEXT rob{VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT};
        rob.storageBuffers = rob.uniformBuffers = rob.vertexInputs = VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_DISABLED_EXT;
        rob.images = VK_PIPELINE_ROBUSTNESS_IMAGE_BEHAVIOR_DISABLED_EXT;
        if (robust_ext) cpi.pNext = &rob;
        VkPipeline pipe;
        if (VkResult made = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipe); made != VK_SUCCESS) {
            std::printf("%s: FAILED (%d)\n", name.c_str(), int(made));
            ++failed;
            continue;
        }
        VkShaderStatisticsInfoAMD st{};
        size_t sz = sizeof(st);
        vkGetShaderInfoAMD(dev, pipe, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_INFO_TYPE_STATISTICS_AMD, &sz, &st);
        size_t dn = 0;
        vkGetShaderInfoAMD(dev, pipe, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &dn, nullptr);
        std::string dis(dn, '\0');
        vkGetShaderInfoAMD(dev, pipe, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_INFO_TYPE_DISASSEMBLY_AMD, &dn, dis.data());
        dis.resize(std::strlen(dis.c_str()));
        char head[256];
        std::snprintf(head, sizeof head, "vgpr=%u sgpr=%u lds=%zu scratch=%zu push=%u wave=%u",
                      st.resourceUsage.numUsedVgprs, st.resourceUsage.numUsedSgprs,
                      st.resourceUsage.ldsUsageSizeInBytes, st.resourceUsage.scratchMemUsageInBytes, rf.push_bytes, wave);
        std::printf("%s: %s\n", name.c_str(), head);
        std::ofstream o(out + "/" + name + ".isa", std::ios::binary);
        o << "; " << name << " " << head << "\n" << dis;
        vkDestroyPipeline(dev, pipe, nullptr);
        vkDestroyShaderModule(dev, sm, nullptr);
        vkDestroyPipelineLayout(dev, pl, nullptr);
        vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    }
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    return failed ? 2 : 0;
}
