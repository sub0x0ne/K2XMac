// One colour target with optional presentation to a Cocoa CAMetalLayer.
// Render translated RSX programs, then copy the attachment before signalling
// the RSX reference so the PPU observes the guest's A8R8G8B8 byte order.
#include "moltenvk.h"
#include "frame_capture.h"
#define VK_USE_PLATFORM_METAL_EXT
#include <vulkan/vulkan.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <arm_neon.h>
#include <array>
#include <map>
#include <tuple>
#include <memory>
#include <vector>

namespace {
std::atomic<u32> completed, draws, presentations;
std::atomic<u32> allocations, uploads, pipelineBuilds, readbacks, submissions, directSamples;
void* layer = nullptr;
std::atomic<bool> displayOnly{}, resized{};
std::atomic<u32> swapchains{};
constexpr auto format = VK_FORMAT_R8G8B8A8_UNORM;
#define VK_CHECK(call) do { VkResult result = (call); if (result != VK_SUCCESS) \
    kz_fatal(nullptr, "MoltenVK %s failed (%d)", #call, int(result)); } while (0)

struct Device {
    bool precise=false, bc=false, bounds=false;
    VkInstance instance{};
    VkSurfaceKHR surface{};
    VkSwapchainKHR swapchain{};
    VkExtent2D extent{};
    std::vector<VkImage> images;
    // A render-complete semaphore belongs to a swapchain image. Reacquiring
    // that image guarantees the presentation engine consumed its previous wait.
    std::vector<VkSemaphore> ready;
    void createSwapchain();
    VkPhysicalDevice gpu{};
    VkDevice device{};
    VkQueue queue{};
    VkCommandPool pool{};
    VkRenderPass pass{}, multisamplePass{}, mrt[3]{}, loadPass[8]{};
    VkRenderPass renderPass(bool aa,u32 count) const {
        if (count==1) return aa ? multisamplePass : pass;
        if (aa || count<2 || count>4 || !mrt[count-2]) kz_fatal(nullptr,"unsupported MRT configuration");
        return mrt[count-2];
    }
    VkPhysicalDeviceMemoryProperties memory{};

    VkFormat depthFormat{};
    VkDescriptorSetLayout stateLayout{}, textureLayout{};
    VkPipelineLayout pipelineLayout{};
    using Key = std::tuple<std::shared_ptr<const MvkPrograms>,MvkRaster,u32,bool,bool>;
    std::map<Key,VkPipeline> pipelines;
    VkPipeline pipeline(const MvkDraw& draw);

    Device() {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "K2XMac offscreen";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ci.pApplicationInfo = &app;
        const char* instanceExts[] = {VK_KHR_SURFACE_EXTENSION_NAME,VK_EXT_METAL_SURFACE_EXTENSION_NAME};
        if (layer) { ci.enabledExtensionCount=2; ci.ppEnabledExtensionNames=instanceExts; }
        // Direct MoltenVK linkage, not a Vulkan loader with multiple ICDs.
        VK_CHECK(vkCreateInstance(&ci, nullptr, &instance));
        if (layer) {
            VkMetalSurfaceCreateInfoEXT metal{VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT};
            metal.pLayer = layer;
            VK_CHECK(vkCreateMetalSurfaceEXT(instance,&metal,nullptr,&surface));
        }
        u32 n = 0;
        VK_CHECK(vkEnumeratePhysicalDevices(instance, &n, nullptr));
        if (!n) kz_fatal(nullptr, "MoltenVK found no device");
        std::vector<VkPhysicalDevice> devices(n);
        VK_CHECK(vkEnumeratePhysicalDevices(instance, &n, devices.data()));
        u32 family = 0;
        for (auto candidate : devices) {
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &n, nullptr);
            std::vector<VkQueueFamilyProperties> families(n);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &n, families.data());
            for (family = 0; family < n; ++family) {
                VkBool32 supports = VK_TRUE;
                if (surface) VK_CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(candidate,family,surface,&supports));
                if (supports && (families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { gpu = candidate; break; }
            }
            if (gpu) break;
        }
        if (!gpu) kz_fatal(nullptr, "no Vulkan graphics queue");
        VkPhysicalDeviceProperties props;
        VkPhysicalDeviceFeatures f;
        vkGetPhysicalDeviceProperties(gpu, &props);
        vkGetPhysicalDeviceFeatures(gpu, &f);
        vkGetPhysicalDeviceMemoryProperties(gpu, &memory);
        auto depth = [&](VkFormat fmt) {
            VkFormatProperties p;
            vkGetPhysicalDeviceFormatProperties(gpu, fmt, &p);
            return !!(p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT);
        };
        kz_log("MoltenVK: %s, Vulkan %u.%u, BC=%u independentBlend=%u D24S8=%d D32S8=%d depthBounds=%u",
            props.deviceName, VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
            f.textureCompressionBC, f.independentBlend, depth(VK_FORMAT_D24_UNORM_S8_UINT),
            depth(VK_FORMAT_D32_SFLOAT_S8_UINT), f.depthBounds);
        VK_CHECK(vkEnumerateDeviceExtensionProperties(gpu, nullptr, &n, nullptr));
        std::vector<VkExtensionProperties> exts(n);
        VK_CHECK(vkEnumerateDeviceExtensionProperties(gpu, nullptr, &n, exts.data()));
        const char* subset = "VK_KHR_portability_subset";
        float priority = 1;
        VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueFamilyIndex = family; qi.queueCount = 1; qi.pQueuePriorities = &priority;
        VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        VkPhysicalDeviceFeatures enabled{};
        bc=bool(f.textureCompressionBC);
        enabled.textureCompressionBC=f.textureCompressionBC;
        enabled.independentBlend=f.independentBlend;
        enabled.depthBounds=f.depthBounds; bounds=bool(f.depthBounds);
        enabled.occlusionQueryPrecise=f.occlusionQueryPrecise;
        precise=bool(f.occlusionQueryPrecise);
        di.pEnabledFeatures=&enabled;
        di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
        std::vector<const char*> names;
        for (auto& ext : exts) if (!strcmp(ext.extensionName, subset)) names.push_back(subset);
        if (surface) names.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        di.enabledExtensionCount=u32(names.size()); di.ppEnabledExtensionNames=names.data();
        VK_CHECK(vkCreateDevice(gpu, &di, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);
        if (surface) createSwapchain();
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = family;
        VK_CHECK(vkCreateCommandPool(device, &pi, nullptr, &pool));
        depthFormat = depth(VK_FORMAT_D24_UNORM_S8_UINT) ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
        if (!depth(depthFormat)) kz_fatal(nullptr,"no supported depth/stencil attachment");
        const VkDescriptorSetLayoutBinding bindings[] = {
            {0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_VERTEX_BIT,nullptr},
            {1,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1,VK_SHADER_STAGE_VERTEX_BIT,nullptr},
            {2,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr}};
        VkDescriptorSetLayoutCreateInfo layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        layout.bindingCount = std::size(bindings); layout.pBindings = bindings;
        VK_CHECK(vkCreateDescriptorSetLayout(device,&layout,nullptr,&stateLayout));
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        VkDescriptorSetLayoutBinding tex[mvkTextureUnits]{};
        for (u32 i=0;i<mvkTextureUnits;++i)
            tex[i]={i,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_FRAGMENT_BIT,nullptr};
        layout.bindingCount=mvkTextureUnits; layout.pBindings=tex;
        VK_CHECK(vkCreateDescriptorSetLayout(device,&layout,nullptr,&textureLayout));
        VkDescriptorSetLayout sets[] = {stateLayout,textureLayout};
        pl.setLayoutCount = 2; pl.pSetLayouts = sets;
        VK_CHECK(vkCreatePipelineLayout(device,&pl,nullptr,&pipelineLayout));
        VkAttachmentDescription attachment{};
        attachment.format = format; attachment.samples = VK_SAMPLE_COUNT_1_BIT;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        attachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        auto z = attachment;
        z.format = depthFormat; z.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        z.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        z.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkAttachmentDescription attachments[] = {attachment,z};
        VkAttachmentReference zr{1,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.pDepthStencilAttachment = &zr;
        sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
        VkSubpassDependency dep{0, VK_SUBPASS_EXTERNAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0};
        VkRenderPassCreateInfo ri{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        ri.attachmentCount = 2; ri.subpassCount = ri.dependencyCount = 1;
        ri.pAttachments = attachments; ri.pSubpasses = &sub; ri.pDependencies = &dep;
        VK_CHECK(vkCreateRenderPass(device, &ri, nullptr, &pass));
        // Load and clear variants are render-pass compatible; they share the
        // original framebuffer and pipelines. An aspect not loaded is cleared.
        for (u32 flags=1;flags<8;++flags) {
            VkAttachmentDescription desc[]={attachment,z};
            if (flags&1) {
                desc[0].initialLayout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                desc[0].loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
            }
            if (flags&6) desc[1].initialLayout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            if (flags&2) desc[1].loadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
            if (flags&4) desc[1].stencilLoadOp=VK_ATTACHMENT_LOAD_OP_LOAD;
            auto info=ri; info.pAttachments=desc;
            VK_CHECK(vkCreateRenderPass(device,&info,nullptr,&loadPass[flags]));
        }
        // Keep depth at index 1 for all render passes. B, C and D follow it.
        if (f.independentBlend) {
            VkAttachmentDescription targets[]={attachment,z,attachment,attachment,attachment};
            VkAttachmentReference refs[]={ref,{2,ref.layout},{3,ref.layout},{4,ref.layout}};
            for (u32 count=2; count<=4 && count<=props.limits.maxColorAttachments; ++count) {
                auto description=sub;
                description.colorAttachmentCount=count; description.pColorAttachments=refs;
                auto info=ri;
                info.pSubpasses=&description; info.attachmentCount=count+1; info.pAttachments=targets;
                VK_CHECK(vkCreateRenderPass(device,&info,nullptr,&mrt[count-2]));
            }
        }
        const auto sampleCounts = props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts &
                                  props.limits.framebufferStencilSampleCounts;
        if (sampleCounts & VK_SAMPLE_COUNT_4_BIT) {
            auto resolve = attachment;
            resolve.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.samples = z.samples = VK_SAMPLE_COUNT_4_BIT;
            attachment.storeOp = z.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            VkAttachmentDescription aa[] = {attachment,z,resolve};
            VkAttachmentReference resolved{2,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            sub.pResolveAttachments = &resolved;
            ri.attachmentCount = 3; ri.pAttachments = aa;
            VK_CHECK(vkCreateRenderPass(device,&ri,nullptr,&multisamplePass));
        }
    }
    VkDeviceMemory allocate(const VkMemoryRequirements& req, VkMemoryPropertyFlags needed) const {
        for (u32 i=0; i<memory.memoryTypeCount; ++i) {
            if (!(req.memoryTypeBits & (1u << i)) || (memory.memoryTypes[i].propertyFlags & needed) != needed) continue;
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size; ai.memoryTypeIndex = i;
            VkDeviceMemory mem;
            VK_CHECK(vkAllocateMemory(device, &ai, nullptr, &mem));
            ++allocations;
            return mem;
        }
        kz_fatal(nullptr, "no compatible memory for offscreen attachment or readback");
    }
    ~Device() {
        vkDeviceWaitIdle(device);
        for (auto& [_,p] : pipelines) vkDestroyPipeline(device,p,nullptr);
        vkDestroyPipelineLayout(device,pipelineLayout,nullptr);
        vkDestroyDescriptorSetLayout(device,textureLayout,nullptr);
        vkDestroyDescriptorSetLayout(device,stateLayout,nullptr);
        for (auto rp : mrt) if (rp) vkDestroyRenderPass(device,rp,nullptr);
        if (multisamplePass) vkDestroyRenderPass(device,multisamplePass,nullptr);
        for (auto rp : loadPass) if (rp) vkDestroyRenderPass(device,rp,nullptr);
        vkDestroyRenderPass(device, pass, nullptr);
        vkDestroyCommandPool(device, pool, nullptr);
        for (auto signal : ready) vkDestroySemaphore(device,signal,nullptr);
        if (swapchain) vkDestroySwapchainKHR(device,swapchain,nullptr);
        vkDestroyDevice(device, nullptr);
        if (surface) vkDestroySurfaceKHR(instance,surface,nullptr);
        vkDestroyInstance(instance, nullptr);
    }
};

void Device::createSwapchain() {
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu,surface,&caps));
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        kz_fatal(nullptr,"Metal surface cannot receive image transfers");
    u32 n=0;
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu,surface,&n,nullptr));
    std::vector<VkSurfaceFormatKHR> formats(n);
    VK_CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu,surface,&n,formats.data()));
    auto f=std::find_if(formats.begin(),formats.end(),[](auto candidate) {
        return candidate.format==VK_FORMAT_B8G8R8A8_UNORM && candidate.colorSpace==VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    if (f==formats.end()) kz_fatal(nullptr,"no BGRA8 Metal swapchain format");
    VkFormatProperties src, dst;
    vkGetPhysicalDeviceFormatProperties(gpu,format,&src);
    vkGetPhysicalDeviceFormatProperties(gpu,f->format,&dst);
    if (!(src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
        !(src.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ||
        !(dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT))
        kz_fatal(nullptr,"Metal surface blit unavailable");
    extent=caps.currentExtent;
    if (!extent.width || !extent.height || extent.width==UINT32_MAX) kz_fatal(nullptr,"invalid Metal layer dimensions");
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface=surface; info.minImageCount=std::max(2u,caps.minImageCount);
    if (caps.maxImageCount) info.minImageCount=std::min(info.minImageCount,caps.maxImageCount);
    info.imageFormat=f->format; info.imageColorSpace=f->colorSpace; info.imageExtent=extent;
    info.imageArrayLayers=1; info.imageUsage=VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.preTransform=caps.currentTransform; info.compositeAlpha=VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    info.presentMode=VK_PRESENT_MODE_FIFO_KHR; info.clipped=VK_TRUE;
    if (swapchain) {
        VK_CHECK(vkDeviceWaitIdle(device));
        info.oldSwapchain=swapchain;
        for (auto signal : ready) vkDestroySemaphore(device,signal,nullptr);
        ready.clear();
    }
    VK_CHECK(vkCreateSwapchainKHR(device,&info,nullptr,&swapchain));
    if (info.oldSwapchain) vkDestroySwapchainKHR(device,info.oldSwapchain,nullptr);
    ++swapchains;
    VK_CHECK(vkGetSwapchainImagesKHR(device,swapchain,&n,nullptr));
    images.resize(n);
    VK_CHECK(vkGetSwapchainImagesKHR(device,swapchain,&n,images.data()));
    ready.resize(n);
    VkSemaphoreCreateInfo sem{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto& signal : ready) VK_CHECK(vkCreateSemaphore(device,&sem,nullptr,&signal));
    kz_log("Metal swapchain: %ux%u, %u images",extent.width,extent.height,n);
}

static VkBlendFactor factor(u32 value) {
    switch (value) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: kz_fatal(nullptr,"unsupported blend factor %x",value);
    }
}
static VkBlendOp equation(u32 value) {
    switch (value) {
    case 0x8006: return VK_BLEND_OP_ADD;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800a: return VK_BLEND_OP_SUBTRACT;
    case 0x800b: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: kz_fatal(nullptr,"unsupported blend equation %x",value);
    }
}
static VkStencilOp stencil(u32 value) {
    switch (value) {
    case 0: return VK_STENCIL_OP_ZERO;
    case 0x1e00: return VK_STENCIL_OP_KEEP;
    case 0x1e01: return VK_STENCIL_OP_REPLACE;
    case 0x1e02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1e03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150a: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: kz_fatal(nullptr,"unsupported stencil operation %x",value);
    }
}
VkPipeline Device::pipeline(const MvkDraw& draw) {
    Key key{draw.programs,draw.raster,draw.compare,draw.depthTest,draw.depthWrite};
    if (auto it=pipelines.find(key); it!=pipelines.end()) return it->second;
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (int i=0; i<2; ++i) {
        const auto& code = i ? draw.programs->fs : draw.programs->vs;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize=code.size()*4; mi.pCode=code.data();
        auto& stage=stages[i]; stage.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stage.stage=i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT; stage.pName="main";
        VK_CHECK(vkCreateShaderModule(device,&mi,nullptr,&stage.module));
    }
    // The translated VP fetches guest attributes from an SSBO using gl_VertexIndex.
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount=viewport.scissorCount=1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode=VK_POLYGON_MODE_FILL; raster.lineWidth=1;
    raster.depthBiasEnable=VK_TRUE;
    raster.frontFace=draw.raster.counterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (draw.raster.cull) {
        raster.cullMode=draw.raster.cullFace==0x404 ? VK_CULL_MODE_FRONT_BIT :
                        draw.raster.cullFace==0x405 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_AND_BACK;
    }
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples=draw.raster.msaa ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (draw.raster.bounds && !bounds) kz_fatal(nullptr,"device lacks depth bounds testing");
    ds.depthBoundsTestEnable=draw.raster.bounds;
    ds.depthTestEnable=draw.depthTest; ds.depthWriteEnable=draw.depthWrite;
    ds.depthCompareOp=static_cast<VkCompareOp>(draw.compare);
    const auto& rasterState=draw.raster;
    if (rasterState.stencil) {
        ds.stencilTestEnable=VK_TRUE;
        for (u32 i=0;i<2;++i) {
            const auto& op=rasterState.ops[i];
            if (op.func<0x200 || op.func>0x207) kz_fatal(nullptr,"invalid stencil compare");
            auto& face=i ? ds.back : ds.front;
            face.failOp=stencil(op.fail);
            face.depthFailOp=stencil(op.depthFail);
            face.passOp=stencil(op.pass);
            face.compareOp=VkCompareOp(op.func-0x200);
        }
    }
    VkPipelineColorBlendAttachmentState blend{};
    const u32 mask=rasterState.writeMask;
    blend.colorWriteMask=((mask>>16)&1) | ((mask>>7)&2) | ((mask&1)<<2) | ((mask>>21)&8);
    if (rasterState.blend || (rasterState.mrtBlend & 14)) {
        blend.blendEnable=VK_TRUE;
        blend.srcColorBlendFactor=factor(rasterState.src&65535);
        blend.dstColorBlendFactor=factor(rasterState.dst&65535);
        blend.colorBlendOp=equation(rasterState.equation&65535);
        blend.srcAlphaBlendFactor=factor(rasterState.src>>16);
        blend.dstAlphaBlendFactor=factor(rasterState.dst>>16);
        blend.alphaBlendOp=equation(rasterState.equation>>16);
    }
    VkPipelineColorBlendStateCreateInfo color{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState colors[4]{};
    for (u32 i=0;i<rasterState.targets;++i) {
        colors[i]=blend;
        colors[i].blendEnable=i ? ((rasterState.mrtBlend>>i)&1) : rasterState.blend;
        if (i) {
            u32 m=(rasterState.mrtMask>>(4*i))&15;
            colors[i].colorWriteMask=(m>>1) | ((m&1)<<3);
        }
    }
    color.attachmentCount=rasterState.targets; color.pAttachments=colors;
    VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BOUNDS};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount=std::size(dynamic)-(bounds ? 0 : 1); dy.pDynamicStates=dynamic;
    VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.stageCount=2; pi.pStages=stages; pi.pVertexInputState=&vi; pi.pInputAssemblyState=&ia;
    pi.pViewportState=&viewport; pi.pRasterizationState=&raster; pi.pMultisampleState=&ms;
    pi.pDepthStencilState=&ds; pi.pColorBlendState=&color; pi.pDynamicState=&dy;
    pi.layout=pipelineLayout; pi.renderPass=renderPass(draw.raster.msaa,draw.raster.targets);
    VkPipeline resultPipeline;
    VK_CHECK(vkCreateGraphicsPipelines(device,VK_NULL_HANDLE,1,&pi,nullptr,&resultPipeline));
    for (auto& stage : stages) vkDestroyShaderModule(device,stage.module,nullptr);
    ++pipelineBuilds;
    pipelines.emplace(std::move(key),resultPipeline);
    return resultPipeline;
}

struct Buffer {
    VkDevice d;
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkDeviceSize bytes;
    void* mapped=nullptr;
    Buffer(Device& vk,VkDeviceSize size,VkBufferUsageFlags usage,const void* source=nullptr)
        : d(vk.device),bytes(std::max<VkDeviceSize>(size,4)) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size=bytes; info.usage=usage;
        VK_CHECK(vkCreateBuffer(d,&info,nullptr,&buffer));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(d,buffer,&req);
        memory=vk.allocate(req,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VK_CHECK(vkBindBufferMemory(d,buffer,memory,0));
        VK_CHECK(vkMapMemory(d,memory,0,bytes,0,&mapped));
        if (source && size) std::memcpy(mapped,source,size);
    }
    VkDescriptorBufferInfo descriptor() const { return {buffer,0,bytes}; }
    Buffer(const Buffer&) = delete;
    ~Buffer() { vkUnmapMemory(d,memory); vkDestroyBuffer(d,buffer,nullptr); vkFreeMemory(d,memory,nullptr); }
};
struct Image {
    VkDevice d;
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
    Image(Device& vk,u32 width,u32 height,VkFormat fmt,VkImageUsageFlags usage,VkImageAspectFlags aspect, VkSampleCountFlagBits samples=VK_SAMPLE_COUNT_1_BIT, u32 levels=1, bool cube=false) : d(vk.device) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType=VK_IMAGE_TYPE_2D; ii.extent={width,height,1}; ii.format=fmt;
        if (cube) ii.flags=VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        ii.arrayLayers=cube ? 6 : 1; ii.mipLevels=levels; ii.samples=samples; ii.usage=usage;
        VK_CHECK(vkCreateImage(d,&ii,nullptr,&image));
        VkMemoryRequirements req;
        vkGetImageMemoryRequirements(d,image,&req);
        memory=vk.allocate(req,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VK_CHECK(vkBindImageMemory(d,image,memory,0));
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image=image; vi.viewType=cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D; vi.format=fmt;
        vi.subresourceRange={aspect,0,levels,0,ii.arrayLayers};
        VK_CHECK(vkCreateImageView(d,&vi,nullptr,&view));
    }
    Image(const Image&) = delete;
    ~Image() { vkDestroyImageView(d,view,nullptr); vkDestroyImage(d,image,nullptr); vkFreeMemory(d,memory,nullptr); }
};

static VkFormat textureFormat(Device& vk,MvkTexture::Encoding encoding,bool srgb) {
    if (encoding==MvkTexture::Encoding::RGBA) return srgb ? VK_FORMAT_R8G8B8A8_SRGB : format;
    if (!vk.bc) kz_fatal(nullptr,"device does not support BC textures");
    const VkFormat fmt=encoding==MvkTexture::Encoding::BC1 ? (srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK) :
                       encoding==MvkTexture::Encoding::BC2 ? (srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK) :
                       (srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK);
    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(vk.gpu,fmt,&props);
    constexpr auto needed=VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((props.optimalTilingFeatures&needed)!=needed) kz_fatal(nullptr,"unsupported BC texture format %d",int(fmt));
    return fmt;
}

// Descriptor bindings match the original RSX unit numbers, including gaps.
// A change on one unit must not invalidate the other units' image storage.
struct TextureResource {
    VkDevice device;
    VkDescriptorSet sampled;
    u32 unit;
    std::unique_ptr<Image> texture;
    std::unique_ptr<Buffer> staging;
    MvkTexture::Encoding encoding;
    u32 tw, th, levels;
    bool direct, cube, srgb, dirty=true;
    MvkTexture::Filter filter{};
    VkSampler sampler{};
    void configure(Device& vk,const MvkTexture::Filter& f) {
        // Called after the previous submission fence. A sampler-only change
        // never needs a new texture allocation or a transfer.
        if (sampler) vkDestroySampler(vk.device,sampler,nullptr);
        filter=f;
        VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        info.minFilter=(f.min%2)==0 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        info.magFilter=f.mag==2 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        info.mipmapMode=f.min>=5 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.minLod=f.minLod/256.f;
        info.maxLod=levels>1 && f.min>=3 ? f.maxLod/256.f : .25f;
        const VkSamplerAddressMode modes[]={VK_SAMPLER_ADDRESS_MODE_REPEAT,
            VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        info.addressModeU=modes[f.wrapU-1]; info.addressModeV=modes[f.wrapV-1];
        info.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VK_CHECK(vkCreateSampler(vk.device,&info,nullptr,&sampler));
    }
    ~TextureResource() { if (sampler) vkDestroySampler(device,sampler,nullptr); }
    TextureResource(const TextureResource&)=delete;
    bool fits(const MvkTexture& draw) const {
        return draw.unit==unit && draw.encoding==encoding && draw.texWidth==tw && draw.texHeight==th &&
            draw.levels==levels && draw.cube==cube && draw.srgb==srgb && (draw.sourceSlot>=0)==direct;
    }
    void update(Device& vk,const MvkTexture& draw) {
        if (!(draw.filter==filter)) {
            configure(vk,draw.filter);
            if (texture) bind(vk,texture->view);
        }
        dirty=texture && std::memcmp(staging->mapped,draw.texture.data(),draw.texture.size())!=0;
        if (dirty) std::memcpy(staging->mapped,draw.texture.data(),draw.texture.size());
    }
    TextureResource(Device& vk,VkDescriptorSet set,const MvkTexture& draw) :
        device(vk.device),sampled(set),unit(draw.unit),encoding(draw.encoding),tw(draw.texWidth),th(draw.texHeight),
        levels(draw.levels),direct(draw.sourceSlot>=0),cube(draw.cube),srgb(draw.srgb) {
        configure(vk,draw.filter);
        if (direct) return; // bound after both sets of attachments exist
        staging=std::make_unique<Buffer>(vk,draw.texture.size(),VK_BUFFER_USAGE_TRANSFER_SRC_BIT,draw.texture.data());
        texture=std::make_unique<Image>(vk,draw.texWidth,draw.texHeight,textureFormat(vk,encoding,srgb),
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT,VK_SAMPLE_COUNT_1_BIT,levels,cube);
        bind(vk,texture->view);
    }
    void bind(Device& vk,VkImageView view) {
        VkDescriptorImageInfo image{sampler,view,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet tex{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        tex.dstSet=sampled; tex.dstBinding=unit; tex.descriptorCount=1; tex.descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        tex.pImageInfo=&image;
        vkUpdateDescriptorSets(vk.device,1,&tex,0,nullptr);
    }
    void upload(VkCommandBuffer cmd,const MvkTexture& draw) const {
        if (!texture || !dirty) return;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        const u32 faces=cube ? 6 : 1;
        b.image=texture->image; b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,levels,0,faces};
        b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
        VkBufferImageCopy copies[6*13]{};
        const auto faceBytes=draw.texture.size()/faces;
        for (u32 f=0;f<faces;++f) for (u32 l=0;l<levels;++l) {
            auto& copy=copies[f*levels+l];
            copy.bufferOffset=f*faceBytes+draw.mipOffset[l];
            copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,l,f,1};
            copy.imageExtent={std::max(1u,tw>>l),std::max(1u,th>>l),1};
        }
        ++uploads;
        vkCmdCopyBufferToImage(cmd,staging->buffer,texture->image,b.newLayout,faces*levels,copies);
        b.oldLayout=b.newLayout; b.newLayout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,0,0,nullptr,0,nullptr,1,&b);
    }
};

struct Resources {
    Buffer vb,vs,fs,ib;
    VkDescriptorSet descriptors{}, sampled{};
    VkPipeline pipeline;
    std::array<std::unique_ptr<TextureResource>,mvkTextureUnits> textures;
    bool fits(const MvkDraw& draw) const {
        return draw.vertices.size()<=vb.bytes && draw.uniforms.size()*4<=vs.bytes && draw.indices.size()*4<=ib.bytes;
    }
    void updateTextures(Device& vk,const MvkDraw& draw) {
        // Inactive bindings are not accessed by this shader. Drop stale images
        // rather than retaining a full set for every cached draw slot.
        u32 active=0;
        for (const auto& t : draw.textures) {
            active|=1u<<t.unit;
            auto& binding=textures[t.unit];
            if (binding && binding->fits(t)) binding->update(vk,t);
            else binding=std::make_unique<TextureResource>(vk,sampled,t);
        }
        for (u32 i=0;i<mvkTextureUnits;++i) if (!(active & (1u<<i))) textures[i].reset();
    }
    // Called only after the previous submission fence, so these mapped bytes
    // are no longer in use. Compare texture contents, not just its guest address.
    void update(Device& vk,const MvkDraw& draw) {
        pipeline=vk.pipeline(draw);
        if (!draw.vertices.empty()) std::memcpy(vb.mapped,draw.vertices.data(),draw.vertices.size());
        std::memcpy(vs.mapped,draw.uniforms.data(),draw.uniforms.size()*4);
        std::memcpy(fs.mapped,draw.fragmentParams,sizeof draw.fragmentParams);
        std::memcpy(ib.mapped,draw.indices.data(),draw.indices.size()*4);
        updateTextures(vk,draw);
    }
    Resources(Device& vk,VkDescriptorPool pool,const MvkDraw& draw) :
        vb(vk,draw.vertices.size(),VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,draw.vertices.data()),
        vs(vk,draw.uniforms.size()*4,VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,draw.uniforms.data()),
        fs(vk,sizeof draw.fragmentParams,VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,draw.fragmentParams),
        ib(vk,draw.indices.size()*4,VK_BUFFER_USAGE_INDEX_BUFFER_BIT,draw.indices.data()),
        pipeline(vk.pipeline(draw)) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool=pool; ai.descriptorSetCount=1; ai.pSetLayouts=&vk.stateLayout;
        VK_CHECK(vkAllocateDescriptorSets(vk.device,&ai,&descriptors));
        VkDescriptorBufferInfo buffers[] = {vb.descriptor(),vs.descriptor(),fs.descriptor()};
        VkWriteDescriptorSet write[3]{};
        for (u32 i=0;i<3;++i) {
            write[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write[i].dstSet=descriptors; write[i].dstBinding=i; write[i].descriptorCount=1;
            write[i].descriptorType=i ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            write[i].pBufferInfo=&buffers[i];
        }
        vkUpdateDescriptorSets(vk.device,3,write,0,nullptr);
        ai.pSetLayouts=&vk.textureLayout;
        VK_CHECK(vkAllocateDescriptorSets(vk.device,&ai,&sampled));
        updateTextures(vk,draw);
    }
    void upload(VkCommandBuffer cmd,const MvkDraw& draw) const {
        for (const auto& t : draw.textures) textures[t.unit]->upload(cmd,t);
    }
};

struct Attachments {
    VkDevice device;
    u32 width, height;
    Image color, z;
    std::unique_ptr<Image> multisample, extra[3];
    u32 targets;
    VkFramebuffer framebuffer{};
    std::unique_ptr<Buffer> readback, surfaceUpload, zReadback;
    Attachments(Device& vk,u32 w,u32 h,bool aa,u32 count) : device(vk.device), width(w), height(h),
        color(vk,w,h,format,VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT),
        z(vk,w,h,vk.depthFormat,VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
          (aa ? 0u : VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT),VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
          aa ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT) {
        if (aa) multisample=std::make_unique<Image>(vk,w,h,format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                   VK_IMAGE_ASPECT_COLOR_BIT,VK_SAMPLE_COUNT_4_BIT);
        targets=count;
        VkImageView views[5]={aa ? multisample->view : color.view,z.view,color.view};
        for (u32 i=0;i+1<count;++i) {
            extra[i]=std::make_unique<Image>(vk,w,h,format,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,VK_IMAGE_ASPECT_COLOR_BIT);
            views[i+2]=extra[i]->view;
        }
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass=vk.renderPass(aa,count); fi.attachmentCount=aa ? 3 : count+1; fi.pAttachments=views;
        fi.width=w; fi.height=h; fi.layers=1;
        VK_CHECK(vkCreateFramebuffer(device,&fi,nullptr,&framebuffer));
    }
    const Image& output(u32 slot) const { return slot ? *extra[slot-1] : color; }
    ~Attachments() { vkDestroyFramebuffer(device,framebuffer,nullptr); }
};

// A single FIFO submits this context. Guest labels guarantee completion, so
// storage can be reused once the per-submission fence has signalled.
struct Context {
    Device& vk;
    std::unique_ptr<Attachments> target;
    VkDescriptorPool pool{};
    std::vector<std::unique_ptr<Resources>> resources;
    VkCommandBuffer cmd{};
    VkFence fence{};
    VkQueryPool queries{};
    u32 capacity=0;
    std::vector<u64> results;
    void prepareQueries(const MvkFrame& scene) {
        u32 n=0;
        for (const auto& draw : scene.draws) n+=draw.countSamples;
        results.resize(n);
        if (n<=capacity) return;
        if (!vk.precise) kz_fatal(nullptr,"device lacks precise occlusion queries");
        if (queries) vkDestroyQueryPool(vk.device,queries,nullptr);
        capacity=std::max(n,32u);
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType=VK_QUERY_TYPE_OCCLUSION; qi.queryCount=capacity;
        VK_CHECK(vkCreateQueryPool(vk.device,&qi,nullptr,&queries));
    }
    void collect(MvkFrame& scene) {
        if (results.empty()) return;
        VK_CHECK(vkGetQueryPoolResults(vk.device,queries,0,u32(results.size()),results.size()*sizeof(u64),
                                       results.data(),sizeof(u64),VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        size_t index=0;
        for (auto& draw : scene.draws) if (draw.countSamples) draw.samples=results[index++];
    }
    VkSemaphore acquired{};
    explicit Context(Device& dev) : vk(dev) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool=vk.pool; ai.commandBufferCount=1; ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        VK_CHECK(vkAllocateCommandBuffers(vk.device,&ai,&cmd));
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(vk.device,&fi,nullptr,&fence));
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(vk.device,&si,nullptr,&acquired));
    }
    void prepare(const MvkFrame& scene) {
        prepareQueries(scene);
        if (!target || target->width!=scene.width || target->height!=scene.height ||
            target->targets!=scene.targets || bool(target->multisample)!=scene.msaa)
            target=std::make_unique<Attachments>(vk,scene.width,scene.height,scene.msaa,scene.targets);
        const u32 count=u32(scene.draws.size());
        if (!count) return;
        bool fits=resources.size()>=count;
        for (u32 i=0; fits && i<count; ++i) fits=resources[i]->fits(scene.draws[i]);
        if (fits) {
            for (u32 i=0;i<count;++i) resources[i]->update(vk,scene.draws[i]);
            return;
        }
        if (pool) vkDestroyDescriptorPool(vk.device,pool,nullptr);
        resources.clear();
        VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,count},{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,count*2},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,count*mvkTextureUnits}};
        VkDescriptorPoolCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        di.maxSets=2*count; di.poolSizeCount=3; di.pPoolSizes=sizes;
        VK_CHECK(vkCreateDescriptorPool(vk.device,&di,nullptr,&pool));
        for (const auto& draw : scene.draws) resources.push_back(std::make_unique<Resources>(vk,pool,draw));
    }
    ~Context() {
        if (queries) vkDestroyQueryPool(vk.device,queries,nullptr);
        vkDestroyFence(vk.device,fence,nullptr);
        vkDestroySemaphore(vk.device,acquired,nullptr);
        if (pool) vkDestroyDescriptorPool(vk.device,pool,nullptr);
        vkFreeCommandBuffers(vk.device,vk.pool,1,&cmd);
    }
};

static void copy_to_guest(const MvkFrame& scene,const void* data,u32 slot) {
    const auto* src=static_cast<const u8*>(data)+size_t(slot)*scene.width*scene.height*4;
    const auto dstBase=slot ? scene.extra[slot-1].guest : scene.guest;
    const u32 pitch=slot ? scene.extra[slot-1].pitch : scene.pitch;
    for (u32 y=0; y<scene.height; ++y) {
        u8* dst=dstBase+size_t(y)*pitch;
        u32 x=0;
        // RGBA -> ARGB: rotate each little-endian 32-bit lane by a byte.
        for (;x+4<=scene.width;x+=4,src+=16) {
            auto words=vreinterpretq_u32_u8(vld1q_u8(src));
            auto argb=vsriq_n_u32(vshlq_n_u32(words,8),words,24);
            vst1q_u8(dst+x*4,vreinterpretq_u8_u32(argb));
        }
        for (;x<scene.width;++x,src+=4) {
            auto* p=dst+x*4;
            p[0]=src[3]; p[1]=src[0]; p[2]=src[1]; p[3]=src[2];
        }
    }
}

}

MvkStats mvk_stats() { return {allocations.load(),uploads.load(),pipelineBuilds.load(),readbacks.load(),submissions.load(),directSamples.load()}; }
u32 mvk_completed_clears() { return completed.load(); }
u32 mvk_completed_draws() { return draws.load(); }
void mvk_set_layer(void* windowLayer) { layer = windowLayer; }
void mvk_display_only(bool enable) { displayOnly.store(enable); }
void mvk_layer_changed() { resized.store(true); }
bool mvk_has_window() { return layer!=nullptr; }
u32 mvk_swapchains() { return swapchains.load(); }
u32 mvk_presentations() { return presentations.load(); }
namespace {
// Guest Z24S8 is one big-endian word per sample. Vulkan buffer transfers
// address the two aspects independently; on Apple Silicon depth is float.
struct Planes {
    VkDeviceSize step;
    VkBufferImageCopy color{},depth{},stencil{};
    explicit Planes(const MvkFrame& s) : step((VkDeviceSize(s.width)*s.height*4+255)&~VkDeviceSize(255)) {
        color.imageExtent=depth.imageExtent=stencil.imageExtent={s.width,s.height,1};
        color.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        depth.imageSubresource={VK_IMAGE_ASPECT_DEPTH_BIT,0,0,1};
        stencil.imageSubresource={VK_IMAGE_ASPECT_STENCIL_BIT,0,0,1};
        depth.bufferOffset=step; stencil.bufferOffset=step*2;
    }
};
static void surfaceBarrier(VkCommandBuffer cmd,const Image& image,bool depth,bool load,bool start) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    b.image=image.image;
    b.subresourceRange={depth ? VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    const auto attachment=depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    const auto stages=depth ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const auto access=depth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT :
                              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    if (load && start) {
        b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
    } else if (load) {
        b.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout=attachment;
        b.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask=access;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,stages,0,0,nullptr,0,nullptr,1,&b);
    } else {
        b.oldLayout=attachment; b.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask=access; b.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd,stages,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
    }
}
static void loadSurface(VkCommandBuffer cmd,Context& ctx,const MvkFrame& s) {
    if (!s.loadMask) return;
    auto& t=*ctx.target;
    Planes p(s);
    if (!t.surfaceUpload) t.surfaceUpload=std::make_unique<Buffer>(ctx.vk,3*p.step,VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    auto* bytes=static_cast<u8*>(t.surfaceUpload->mapped);
    if (s.loadMask&1) {
        for (u32 y=0;y<s.height;++y) for (u32 x=0;x<s.width;++x) {
            const u8* in=s.guest+s.pitch*y+4*x;
            u8* out=bytes+4*(s.width*y+x);
            out[0]=in[1]; out[1]=in[2]; out[2]=in[3]; out[3]=in[0];
        }
        surfaceBarrier(cmd,t.color,false,true,true);
        vkCmdCopyBufferToImage(cmd,t.surfaceUpload->buffer,t.color.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&p.color);
        surfaceBarrier(cmd,t.color,false,true,false);
    }
    if (s.loadMask&6) {
        auto* depths=reinterpret_cast<u32*>(bytes+p.depth.bufferOffset);
        auto* stencil=bytes+p.stencil.bufferOffset;
        for (u32 y=0;y<s.height;++y) for (u32 x=0;x<s.width;++x) {
            const auto word=ld32(s.zeta.guest+y*s.zeta.pitch+4*x), i=y*s.width+x;
            depths[i]=ctx.vk.depthFormat==VK_FORMAT_D32_SFLOAT_S8_UINT ? std::bit_cast<u32>(float(word>>8)/16777215.f) : word>>8;
            stencil[i]=u8(word);
        }
        surfaceBarrier(cmd,t.z,true,true,true);
        if (s.loadMask&2) vkCmdCopyBufferToImage(cmd,t.surfaceUpload->buffer,t.z.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&p.depth);
        if (s.loadMask&4) vkCmdCopyBufferToImage(cmd,t.surfaceUpload->buffer,t.z.image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&p.stencil);
        surfaceBarrier(cmd,t.z,true,true,false);
    }
}
static void storeDepth(VkCommandBuffer cmd,Context& ctx,const MvkFrame& s) {
    if (!s.zeta.guest) return;
    auto& t=*ctx.target;
    Planes p(s);
    if (!t.zReadback) t.zReadback=std::make_unique<Buffer>(ctx.vk,3*p.step,VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    surfaceBarrier(cmd,t.z,true,false,false);
    for (const auto* region : {&p.depth,&p.stencil})
        vkCmdCopyImageToBuffer(cmd,t.z.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,t.zReadback->buffer,1,region);
}
static void publishDepth(Context& ctx,const MvkFrame& s) {
    if (!s.zeta.guest) return;
    Planes p(s);
    auto* bytes=static_cast<const u8*>(ctx.target->zReadback->mapped);
    auto* depths=reinterpret_cast<const u32*>(bytes+p.depth.bufferOffset);
    const auto* stencil=bytes+p.stencil.bufferOffset;
    for (u32 y=0;y<s.height;++y) for (u32 x=0;x<s.width;++x) {
        const u32 i=y*s.width+x;
        u32 depth=depths[i];
        if (ctx.vk.depthFormat==VK_FORMAT_D32_SFLOAT_S8_UINT)
            depth=u32(std::lround(std::clamp(std::bit_cast<float>(depth),0.f,1.f)*16777215.f));
        st32(s.zeta.guest+y*s.zeta.pitch+4*x,(depth<<8)|stencil[i]);
    }
}
static void recordPass(VkCommandBuffer cmd,Context& context,const MvkFrame& scene) {
    auto& vk=context.vk;
    auto& target=*context.target;
    const auto& resources=context.resources;
    const u32 width=scene.width, height=scene.height, argb=scene.argb, depth=scene.depth, count=u32(scene.draws.size());
    loadSurface(cmd,context,scene);
    for (u32 i=0;i<count;++i) resources[i]->upload(cmd,scene.draws[i]);
    VkClearValue clear[5]{};
    clear[1].depthStencil={float(depth>>8)/16777215.f,depth&255};
    const int shifts[] = {16,8,0,24};
    for (int i=0; i<4; ++i) clear[0].color.float32[i] = ((argb >> shifts[i]) & 255) / 255.f;
    VkRenderPassBeginInfo pass{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    pass.renderPass = scene.loadMask ? vk.loadPass[scene.loadMask] : vk.renderPass(scene.msaa,scene.targets); pass.framebuffer = target.framebuffer; pass.renderArea.extent = {width,height};
    for (u32 i=2;i<=scene.targets;++i) clear[i]=clear[0];
    pass.clearValueCount = scene.targets+1; pass.pClearValues = clear;
    u32 q=0;
    if (!context.results.empty()) vkCmdResetQueryPool(cmd,context.queries,0,u32(context.results.size()));
    vkCmdBeginRenderPass(cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport viewport{0,0,float(width),float(height),0,1};
    vkCmdSetViewport(cmd,0,1,&viewport);
    for (u32 i=0; i<count; ++i) {
        const auto& draw=scene.draws[i];
        const auto& r=*resources[i];
        VkRect2D scissor{{int(draw.left),int(draw.top)},{draw.width,draw.height}};
        vkCmdSetScissor(cmd,0,1,&scissor);
        vkCmdSetDepthBias(cmd,0,0,draw.slope);
        if (draw.raster.bounds) vkCmdSetDepthBounds(cmd,draw.minDepth,draw.maxDepth);
        float constants[4];
        for (int k=0;k<4;++k) constants[k]=((draw.blendColor>>shifts[k])&255)/255.f;
        vkCmdSetBlendConstants(cmd,constants);
        if (draw.raster.stencil) for (u32 side=0;side<2;++side) {
            auto face=side ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            vkCmdSetStencilReference(cmd,face,draw.stencil[side].ref);
            vkCmdSetStencilWriteMask(cmd,face,draw.stencil[side].write);
            vkCmdSetStencilCompareMask(cmd,face,draw.stencil[side].read);
        }
        vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,r.pipeline);
        vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,vk.pipelineLayout,0,1,&r.descriptors,0,nullptr);
        if (!draw.textures.empty()) vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,vk.pipelineLayout,1,1,&r.sampled,0,nullptr);
        vkCmdBindIndexBuffer(cmd,r.ib.buffer,0,VK_INDEX_TYPE_UINT32);
        if (draw.countSamples) vkCmdBeginQuery(cmd,context.queries,q,VK_QUERY_CONTROL_PRECISE_BIT);
        vkCmdDrawIndexed(cmd,u32(draw.indices.size()),1,0,0,0);
        if (draw.countSamples) vkCmdEndQuery(cmd,context.queries,q++);
    }
    vkCmdEndRenderPass(cmd);
}
static void readback(VkCommandBuffer cmd,Context& context,const MvkFrame& scene) {
    auto& target=*context.target;
    const u32 width=scene.width, height=scene.height;
    storeDepth(cmd,context,scene);
    if (!target.readback) target.readback=std::make_unique<Buffer>(context.vk,VkDeviceSize(width)*height*4*scene.targets,VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1}; region.imageExtent = {width,height,1};
    for (u32 i=0;i<scene.targets;++i) {
        const auto image=target.output(i).image;
        region.bufferOffset=VkDeviceSize(i)*width*height*4;
        ++readbacks;
        vkCmdCopyImageToBuffer(cmd,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,target.readback->buffer,1,&region);
    }
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&barrier,0,nullptr,0,nullptr);
}

// Pass outputs end in TRANSFER_SRC_OPTIMAL. Transition only sampled slots;
// restore them after the consumer so both sets of pixels can reach the guest.
static void sampleBarrier(VkCommandBuffer cmd,const Image& output,bool forSampling) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.image=output.image;
    barrier.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    barrier.oldLayout=forSampling ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.newLayout=forSampling ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barrier.srcAccessMask=forSampling ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT;
    barrier.dstAccessMask=forSampling ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT;
    const auto from=forSampling ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    const auto to=forSampling ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
    vkCmdPipelineBarrier(cmd,from,to,0,0,nullptr,0,nullptr,1,&barrier);
}
}
void mvk_render(MvkFrame& scene,bool present,MvkFrame* producer) {
    static Device vk;
    auto d=vk.device;
    if ((scene.msaa || (producer && producer->msaa)) && !vk.multisamplePass)
        kz_fatal(nullptr,"4x multisampling unavailable");
    // Nothing is in flight. Reset once, never between recording the two passes.
    VK_CHECK(vkResetCommandPool(d,vk.pool,0));
    // Drop a full cache only between submissions, after the fence and reset.
    if (vk.pipelines.size()>=256) {
        for (auto& [_,p] : vk.pipelines) vkDestroyPipeline(vk.device,p,nullptr);
        vk.pipelines.clear();
    }
    static Context single(vk),multi(vk),source(vk);
    auto& context=scene.msaa ? multi : single;
    if (producer) source.prepare(*producer);
    context.prepare(scene);
    const auto cmd=context.cmd;
    auto& target=*context.target;
    const auto& color=target.color;
    const u32 width=scene.width, height=scene.height;
    const bool show = present && vk.swapchain;
    const bool copy = !scene.scanout && (!show || scene.targets!=1 || scene.zeta.guest || !displayOnly.load() || mvk_capture_pending());
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cmd, &begin));
    bool sampled[4]{};
    if (producer) {
        recordPass(cmd,source,*producer);
        for (size_t i=0;i<scene.draws.size();++i) for (const auto& t : scene.draws[i].textures) {
            int slot=t.sourceSlot;
            if (slot<0) continue;
            if (u32(slot)>=producer->targets) kz_fatal(nullptr,"invalid linked colour output");
            const auto& output=source.target->output(slot);
            if (!sampled[slot]) sampleBarrier(cmd,output,true);
            sampled[slot]=true;
            context.resources[i]->textures[t.unit]->bind(vk,output.view);
            ++directSamples;
        }
    }
    recordPass(cmd,context,scene);
    if (producer) {
        for (u32 i=0;i<producer->targets;++i)
            if (sampled[i]) sampleBarrier(cmd,source.target->output(i),false);
        readback(cmd,source,*producer);
    }
    if (copy) readback(cmd,context,scene);
    VkSemaphore acquired=context.acquired, ready{};
    u32 imageIndex=0;
    if (show) {
        if (resized.exchange(false)) vk.createSwapchain();
        auto result=vkAcquireNextImageKHR(d,vk.swapchain,5000000000ull,acquired,VK_NULL_HANDLE,&imageIndex);
        if (result==VK_ERROR_OUT_OF_DATE_KHR) {
            vk.createSwapchain();
            result=vkAcquireNextImageKHR(d,vk.swapchain,5000000000ull,acquired,VK_NULL_HANDLE,&imageIndex);
        }
        if (result==VK_SUBOPTIMAL_KHR) resized.store(true);
        if (result!=VK_SUCCESS && result!=VK_SUBOPTIMAL_KHR) kz_fatal(nullptr,"swapchain acquire: %d",int(result));
        ready=vk.ready.at(imageIndex);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        b.image=vk.images.at(imageIndex); b.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
        b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
        VkImageBlit blit{};
        blit.srcSubresource=blit.dstSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        blit.srcOffsets[1]={int(width),int(height),1};
        blit.dstOffsets[1]={int(vk.extent.width),int(vk.extent.height),1};
        vkCmdBlitImage(cmd,color.image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,b.image,b.newLayout,1,&blit,VK_FILTER_LINEAR);
        b.oldLayout=b.newLayout; b.newLayout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask=0;
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,0,nullptr,0,nullptr,1,&b);
    }
    VK_CHECK(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1; submit.pCommandBuffers = &cmd;
    VkPipelineStageFlags waitStage=VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (show) {
        submit.waitSemaphoreCount=1; submit.pWaitSemaphores=&acquired; submit.pWaitDstStageMask=&waitStage;
        submit.signalSemaphoreCount=1; submit.pSignalSemaphores=&ready;
    }
    VK_CHECK(vkResetFences(d,1,&context.fence));
    VK_CHECK(vkQueueSubmit(vk.queue,1,&submit,context.fence));
    ++submissions;
    bool presented=false;
    if (show) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount=1; pi.pWaitSemaphores=&ready;
        pi.swapchainCount=1; pi.pSwapchains=&vk.swapchain; pi.pImageIndices=&imageIndex;
        auto result=vkQueuePresentKHR(vk.queue,&pi);
        presented=result==VK_SUCCESS || result==VK_SUBOPTIMAL_KHR;
        if (result==VK_ERROR_OUT_OF_DATE_KHR || result==VK_SUBOPTIMAL_KHR) resized.store(true);
        else if (!presented) kz_fatal(nullptr,"swapchain present: %d",int(result));
    }
    VK_CHECK(vkWaitForFences(d,1,&context.fence,VK_TRUE,10000000000ull));
    if (presented) ++presentations;
    context.collect(scene);
    if (producer) source.collect(*producer);
    if (producer) {
        publishDepth(source,*producer);
        for (u32 i=0;i<producer->targets;++i) copy_to_guest(*producer,source.target->readback->mapped,i);
        draws+=u32(producer->draws.size());
        ++completed;
    }
    publishDepth(context,scene);
    if (copy) for (u32 i=0;i<scene.targets;++i) copy_to_guest(scene,target.readback->mapped,i);
    draws += u32(scene.draws.size());
    if (!(scene.loadMask&1)) ++completed;
}