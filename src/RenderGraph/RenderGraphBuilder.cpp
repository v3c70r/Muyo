#include "RenderGraphBuilder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Debug.h"
#include "DependencyGraph.h"
#include "PipelineCache.h"
#include "PipelineKey.h"
#include "PipelineStateBuilder.h"
#include "QueryPool.h"
#include "RenderGraph/ResourceUseResolver.h"
#include "RenderGraphBarrier.h"
#include "RenderGraphExecutor.h"
#include "RenderGraphShader.h"
#include "RenderGraphTiming.h"
#include "ShaderAssetManager.h"
#include "ShaderCache.h"
#include "ShaderReflectionFetcher.h"
#include "ShaderStageLayout.h"
#include "TransientMemoryPlanner.h"
#include "TransientResources.h"
#include "VkExtFuncsLoader.h"
#include "vulkan/vulkan_core.h"

namespace
{
#if defined(_WIN32)
std::optional<std::string> EnvironmentValue(const char* name)
{
    char* value = nullptr;
    if (_dupenv_s(&value, nullptr, name) != 0 || value == nullptr)
    {
        return std::nullopt;
    }

    std::string result(value);
    free(value);
    return result;
}
#else
std::optional<std::string> EnvironmentValue(const char* name)
{
    if (const char* value = std::getenv(name))
    {
        return std::string(value);
    }
    return std::nullopt;
}
#endif

/// One spelling for the node-local heap-index key: `handle#usage`, with an image-range suffix when the use
/// declared one. Kept in one place because a divergent edit in either writer/reader makes `GetHeapIndex`
/// silently return nullopt.
///
/// @param handle     Resource handle.
/// @param usage      Semantic role.
/// @param imageRange Declared image range, or nothing for a whole-image or non-image use.
/// @return The map key for the use.
std::string HeapIndexKey(const Muyo::RenderGraph::ResourceHandle& handle, Muyo::RenderGraph::ResourceUsage usage,
                         std::optional<Muyo::RenderGraph::ImageSubresourceRange> imageRange = std::nullopt)
{
    std::string key = handle + "#" + std::to_string(static_cast<uint32_t>(usage));
    if (imageRange.has_value())
    {
        key += "#m" + std::to_string(imageRange->baseMip) + "+" + std::to_string(imageRange->mipCount) + "l" +
               std::to_string(imageRange->baseLayer) + "+" + std::to_string(imageRange->layerCount);
    }
    return key;
}

/// Store one use's heap index under its declared range key, and under the whole-image key too when the range
/// is an explicit spelling of the whole image. The alias means a caller may look a whole-image use up either
/// with the range it declared or with nothing, matching `GetHeapIndex`'s two obvious spellings.
///
/// @param indices   The node's (or execution's) use-key map to fill.
/// @param use       The resolved use.
/// @param pResource Resolved resource, or null.
/// @param index     Heap index to store.
void StoreHeapIndex(std::unordered_map<std::string, uint32_t>& indices,
                    const Muyo::RenderGraph::ResolvedResourceUse& use,
                    const Muyo::RenderGraph::IGraphResource* pResource, uint32_t index)
{
    indices[HeapIndexKey(use.handle, use.usage, use.imageRange)] = index;
    if (!use.imageRange.has_value() || pResource == nullptr ||
        pResource->GetResourceKind() != Muyo::RenderGraph::ResourceKind::IMAGE)
    {
        return;
    }
    const auto* pImage = static_cast<const Muyo::RenderGraph::IGraphImage*>(pResource);
    if (Muyo::RenderGraph::IsWholeImageSubresourceRange(*use.imageRange, pImage->GetImageMipCount(),
                                                        pImage->GetImageLayerCount()))
    {
        indices[HeapIndexKey(use.handle, use.usage)] = index;
    }
}

/// @param seed  Running hash.
/// @param value Field to mix in.
/// @return The combined hash (the boost::hash_combine mix).
std::size_t CombineDescriptorHash(std::size_t seed, std::size_t value)
{
    return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

/// @param usage A resource use's semantic role.
/// @return True when the role is bound through a descriptor-heap buffer descriptor.
bool IsHeapBufferUsage(Muyo::RenderGraph::ResourceUsage usage)
{
    return usage == Muyo::RenderGraph::ResourceUsage::STORAGE_BUFFER ||
           usage == Muyo::RenderGraph::ResourceUsage::UNIFORM_BUFFER ||
           usage == Muyo::RenderGraph::ResourceUsage::DRAW_COMMAND_BUFFER;
}

/// Validate an imported acceleration structure against the graph's host-owned import contract (#400 M6).
///
/// Checks every field the graph can observe: the structure handle, the backing buffer, the backing buffer's
/// usage flags and the structure's device address. The creation offset and the geometry/instance input buffers
/// used by a build are host-owned and invisible to the graph; the 256-byte check on the device address is the
/// graph's observable enforcement of the aligned creation offset, and the backing-buffer bits are checked
/// where the host reports them through `IGraphAccelerationStructure::GetBackingBufferUsage()`.
///
/// Shared by `ImportResource` (at import) and `ValidateNodeAccelerationStructures` (at Build and Execute) so
/// an invalid structure is rejected with one named error at whichever point it first appears.
///
/// @param sPrefix Prefix naming the caller and structure, ending in "but ", ": " or equivalent.
/// @param accelerationStructure Imported structure to check.
/// @throws std::runtime_error if the handle or backing buffer is null, either backing-buffer bit is missing,
///         the device address is zero, or the device address is not a multiple of 256.
void ValidateAccelerationStructureContract(const std::string& sPrefix,
                                           const Muyo::RenderGraph::IGraphAccelerationStructure& accelerationStructure)
{
    if (accelerationStructure.GetAccelerationStructure() == VK_NULL_HANDLE)
    {
        throw std::runtime_error(sPrefix + "its imported VkAccelerationStructureKHR handle is null.");
    }
    if (accelerationStructure.GetBackingBuffer() == VK_NULL_HANDLE)
    {
        throw std::runtime_error(sPrefix +
                                 "it has no backing buffer; the graph barriers and hands over that buffer, so the "
                                 "structure must be created in one.");
    }
    const VkBufferUsageFlags missingUsage =
        Muyo::RenderGraph::kAccelerationStructureBackingBufferUsage & ~accelerationStructure.GetBackingBufferUsage();
    if (missingUsage != 0)
    {
        std::string sMissing;
        if ((missingUsage & VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR) != 0)
        {
            sMissing = "VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR";
        }
        if ((missingUsage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0)
        {
            if (!sMissing.empty()) sMissing += " and ";
            sMissing += "VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT";
        }
        throw std::runtime_error(sPrefix + "its backing buffer was created without " + sMissing +
                                 "; create it with both bits so the structure has storage and a device address.");
    }
    const VkDeviceAddress address = accelerationStructure.GetDeviceAddress();
    if (address == 0)
    {
        throw std::runtime_error(sPrefix + "its device address is zero; create the structure before Build.");
    }
    if ((address % Muyo::RenderGraph::kAccelerationStructureAlignment) != 0)
    {
        throw std::runtime_error(sPrefix + "its device address " + std::to_string(address) + " is not a multiple of " +
                                 std::to_string(Muyo::RenderGraph::kAccelerationStructureAlignment) +
                                 "; create it from a 256-byte-aligned backing-buffer offset (the allocator's "
                                 "PoolType::BVH pool meets that bound).");
    }
}

VkImageAspectFlags AspectForFormat(VkFormat format)
{
    if (Muyo::RenderGraph::HasStencilAspect(format))
    {
        return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    if (Muyo::RenderGraph::IsDepthStencilFormat(format)) return VK_IMAGE_ASPECT_DEPTH_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

uint32_t AlignUp(uint32_t nSize, uint32_t nAlignment) { return (nSize + nAlignment - 1) / nAlignment * nAlignment; }

/// @param baseExtent Base extent of an image.
/// @param baseMip    First mip level of the range being described.
/// @return The extent of that mip level, clamped to at least 1x1; a shift is clamped so an unvalidated level
///         cannot invoke undefined behaviour.
VkExtent2D MipExtent(VkExtent2D baseExtent, uint32_t baseMip)
{
    const uint32_t nShift = std::min(baseMip, 31u);
    return {std::max(1u, baseExtent.width >> nShift), std::max(1u, baseExtent.height >> nShift)};
}

/// @param use         An attachment use whose range has been bounds-validated.
/// @param imageExtent Base extent of the image.
/// @return The extent the attachment covers: the image extent reduced by the use's base mip level.
VkExtent2D EffectiveAttachmentExtent(const Muyo::RenderGraph::ResolvedResourceUse& use, VkExtent2D imageExtent)
{
    return MipExtent(imageExtent, use.imageRange.has_value() ? use.imageRange->baseMip : 0);
}

/// Build the view create info for one image use.
///
/// A whole-image use, or an explicit range equal to the whole image, returns the image's own view create info
/// so the whole-image descriptor key and attachment path stay byte-for-byte what they were. A partial range
/// produces a derived create info with the use's mip/layer rectangle and the matching view type: `2D` for one
/// layer, `2D_ARRAY` for more, satisfying `VUID-VkImageViewCreateInfo-imageViewType-04973`.
///
/// `VK_EXT_descriptor_heap` writes an image descriptor from a `VkImageViewCreateInfo` directly, so this is
/// the per-use view the sampled and storage descriptor paths use; the rendered-attachment path materialises a
/// `VkImageView` from the same description through `RenderGraphBuilder::Impl::ResolveAttachmentView`.
///
/// @param use   The resolved image use; its range is validated here against the image's counts.
/// @param image The resolved image.
/// @return The view create info identifying the per-use view.
/// @throws std::runtime_error if the image's whole-image view type is neither 2D nor 2D-array (a partial range
///         cannot be derived from a cube or other view type), or the declared range is invalid.
VkImageViewCreateInfo ResolveImageUseViewCreateInfo(const Muyo::RenderGraph::ResolvedResourceUse& use,
                                                    const Muyo::RenderGraph::IGraphImage& image)
{
    const VkImageViewCreateInfo& wholeView = image.GetImageViewCreateInfo();
    if (!use.imageRange.has_value())
    {
        return wholeView;
    }
    const uint32_t nMips = image.GetImageMipCount();
    const uint32_t nLayers = image.GetImageLayerCount();
    const Muyo::RenderGraph::ImageSubresourceRange effective =
        Muyo::RenderGraph::ResolveEffectiveImageRange(use, nMips, nLayers);
    if (Muyo::RenderGraph::IsWholeImageSubresourceRange(effective, nMips, nLayers))
    {
        return wholeView;
    }
    if (wholeView.viewType != VK_IMAGE_VIEW_TYPE_2D && wholeView.viewType != VK_IMAGE_VIEW_TYPE_2D_ARRAY)
    {
        throw std::runtime_error(
            "Image '" + use.handle +
            "' is used with a partial imageRange, but its whole-image view is not a 2D or 2D-array view, so a "
            "per-subresource view cannot be derived from it. Use the whole image or import a 2D image.");
    }
    VkImageViewCreateInfo view = wholeView;
    view.viewType = Muyo::RenderGraph::ImageViewTypeForArrayLayers(effective.layerCount);
    view.subresourceRange.baseMipLevel = effective.baseMip;
    view.subresourceRange.levelCount = effective.mipCount;
    view.subresourceRange.baseArrayLayer = effective.baseLayer;
    view.subresourceRange.layerCount = effective.layerCount;
    return view;
}

/// RAII Vulkan command-buffer label for one node.
///
/// The graph emits the Vulkan label itself and no longer composes the engine's capture-tool marker: that
/// marker's backend is host policy, and reaching it made `muyo_rg` depend on the engine for a label
/// (#272). A host that wants capture-tool scopes wraps its own callback or records its own ranges.
class CommandBufferLabel
{
public:
    /// @param device        Device that owns @p commandBuffer; the label is resolved from it.
    /// @param commandBuffer Command buffer to label.
    /// @param name          Label text.
    /// @param pMarker       Host capture marker, or null for none. Its scope nests outside the Vulkan label,
    ///                      matching the order the engine's `ScopedMarker` used.
    CommandBufferLabel(VkDevice device, VkCommandBuffer commandBuffer, const std::string& name,
                       Muyo::RenderGraph::IGraphCaptureMarker* pMarker)
        : m_device(device), m_commandBuffer(commandBuffer), m_marker(pMarker)
    {
        if (m_marker != nullptr) m_marker->Begin(name);
        Muyo::beginMarker(m_device, commandBuffer, std::string(name), 0);
    }
    /// End the label and then the capture marker.
    ~CommandBufferLabel()
    {
        Muyo::endMarker(m_device, m_commandBuffer);
        if (m_marker != nullptr) m_marker->End();
    }

    /// Owns a label scope, so it is not copyable.
    CommandBufferLabel(const CommandBufferLabel&) = delete;
    /// See the copy constructor.
    CommandBufferLabel& operator=(const CommandBufferLabel&) = delete;

private:
    VkDevice m_device = VK_NULL_HANDLE;                          ///< Device that owns the command buffer.
    VkCommandBuffer m_commandBuffer = VK_NULL_HANDLE;            ///< Labelled command buffer.
    Muyo::RenderGraph::IGraphCaptureMarker* m_marker = nullptr;  ///< Host capture marker, or null.
};
}  // namespace

namespace Muyo::RenderGraph
{
namespace
{
/// Returns the diagnostic spelling of a graph memory usage.
/// @param usage The declared memory usage.
/// @return The spelling used in diagnostics, for example `AutoPreferDevice`.
const char* GraphMemoryUsageName(GraphMemoryUsage usage)
{
    switch (usage)
    {
        case GraphMemoryUsage::Unknown:
            return "Unknown";
        case GraphMemoryUsage::GpuOnly:
            return "GpuOnly";
        case GraphMemoryUsage::CpuOnly:
            return "CpuOnly";
        case GraphMemoryUsage::CpuToGpu:
            return "CpuToGpu";
        case GraphMemoryUsage::GpuToCpu:
            return "GpuToCpu";
        case GraphMemoryUsage::CpuCopy:
            return "CpuCopy";
        case GraphMemoryUsage::GpuLazilyAllocated:
            return "GpuLazilyAllocated";
        case GraphMemoryUsage::Auto:
            return "Auto";
        case GraphMemoryUsage::AutoPreferDevice:
            return "AutoPreferDevice";
        case GraphMemoryUsage::AutoPreferHost:
            return "AutoPreferHost";
    }
    return "(invalid GraphMemoryUsage)";
}

/// Reject a declaration that cannot describe a valid allocation (#127).
///
/// A desc is input from the author: a zero size, an undefined format or a zero usage flag set cannot be
/// turned into a valid resource, and letting it through moves the failure to the allocator or to a driver
/// VUID that names a handle. Rejected here, at the declaration line.
/// @param handle Resource being declared, so the message names it.
/// @param desc   Its declaration.
void ValidateResourceDesc(const std::string& handle, const ResourceDesc& desc)
{
    std::visit(
        [&](const auto& d)
        {
            using T = std::decay_t<decltype(d)>;
            if constexpr (std::is_same_v<T, BufferResourceDesc>)
            {
                if (d.count == 0)
                {
                    throw std::runtime_error("AddResource('" + handle + "') declares a buffer with count 0.");
                }
                if (d.stride == 0)
                {
                    throw std::runtime_error("AddResource('" + handle + "') declares a buffer with stride 0.");
                }
                if (d.lifetime == ResourceLifetime::Transient &&
                    (d.memoryProperties == GraphMemoryUsage::Auto ||
                     d.memoryProperties == GraphMemoryUsage::AutoPreferDevice ||
                     d.memoryProperties == GraphMemoryUsage::AutoPreferHost))
                {
                    throw std::runtime_error(
                        "AddResource('" + handle + "') declares a transient buffer with memoryProperties " +
                        GraphMemoryUsageName(d.memoryProperties) +
                        ". Auto* usage resolves at allocation time from the resource's create info, which a " +
                        "transient buffer's aliasing block does not carry; declare a concrete usage (e.g. " +
                        "GpuOnly) or make the resource Persistent.");
                }
            }
            else
            {
                if (d.extent.width == 0 || d.extent.height == 0)
                {
                    throw std::runtime_error("AddResource('" + handle + "') declares an image with a zero extent (" +
                                             std::to_string(d.extent.width) + "x" + std::to_string(d.extent.height) +
                                             ").");
                }
                if (d.format == VK_FORMAT_UNDEFINED)
                {
                    throw std::runtime_error("AddResource('" + handle +
                                             "') declares an image with VK_FORMAT_UNDEFINED.");
                }
                if (d.mips == 0 || d.layers == 0)
                {
                    throw std::runtime_error("AddResource('" + handle + "') declares an image with " +
                                             std::to_string(d.mips) + " mips and " + std::to_string(d.layers) +
                                             " layers; both must be at least 1.");
                }
                if (!IsValidSampleCount(d.sampleCount))
                {
                    throw std::runtime_error("AddResource('" + handle +
                                             "') declares an image with an invalid sampleCount value " +
                                             std::to_string(static_cast<uint32_t>(d.sampleCount)) +
                                             "; use VK_SAMPLE_COUNT_1_BIT, 2, 4, 8, 16, 32 or 64.");
                }
                if (SampleCountValue(d.sampleCount) > 1 && d.mips > 1)
                {
                    throw std::runtime_error("AddResource('" + handle + "') declares a multisampled image (" +
                                             NameOfSampleCount(d.sampleCount) + ") with " + std::to_string(d.mips) +
                                             " mip levels; Vulkan requires mips == 1 when sampleCount is above 1 "
                                             "(VUID-VkImageCreateInfo-samples-02257).");
                }
            }
            if (d.usage == 0)
            {
                throw std::runtime_error("AddResource('" + handle +
                                         "') declares usage 0, so no operation would be valid for it.");
            }
        },
        desc);
}
}  // namespace

namespace
{
/// Reject a service the graph cannot run without, **before** anything dereferences it. `m_services` is
/// declared ahead of the members whose construction dereferences it, and a member initialiser list runs
/// in declaration order, so a missing entry becomes a named error here rather than a null dereference
/// inside another member's constructor. A throw and not an assert, because a caller can falsify this and
/// the error path has to survive `NDEBUG` (AGENTS.md section 3).
const RenderGraphServices& RequireServices(const RenderGraphServices& services)
{
    if (services.device == nullptr)
    {
        throw std::runtime_error(
            "RenderGraphBuilder: services.device is null. The graph has no device to create pipelines, "
            "command buffers or synchronisation with.");
    }
    if (services.resourceAllocator == nullptr)
    {
        throw std::runtime_error(
            "RenderGraphBuilder: services.resourceAllocator is null. The graph allocates its declared "
            "resources through it.");
    }
    return services;
}
}  // namespace

/// Everything `RenderGraphBuilder` used to declare privately, out of line so its header is the public
/// surface only (#297).
///
/// The nested planning types and the data members are in the order the class had them, because both
/// are load-bearing: `m_services` is declared before the members whose construction dereferences it,
/// and `~Impl` tears the GPU objects down in an order the owning members rely on before they are
/// destroyed.
struct RenderGraphBuilder::Impl
{
    // ── Planning types ──────────────────────────────────────────────────────
    struct RenderGraphNode
    {
        std::string name;
        QueueType queueType = QueueType::GRAPHICS;
        bool async = false;
        std::vector<ResolvedResourceUse> resourceUses;
        std::array<ShaderAssetKey, MAX_SHADER_STAGES> shaders;
        /// Canonical graphics stage layout derived from `shaders` at `AddNode`; empty for compute/RT nodes
        /// and for a shaderless graphics node. Each entry names the declared module that implements it.
        std::vector<DerivedShaderStage> graphicsStages;
        // Ray tracing shader keys: [0] = raygen, [1] = miss, [2] = closest hit.
        std::array<ShaderAssetKey, 3> rtShaders;
        PSODesc psoDesc = {};
        uint32_t costHint = 1;
        std::vector<VkClearValue> attachmentClearValues;
        std::optional<VkClearDepthStencilValue> depthStencilClearValue;
        std::vector<ResolveAttachment> resolveAttachments;
        std::vector<SpecializationValue> specializationConstants;
        RenderGraphNodeCallback execute;
    };

    /// One in-flight execution's host-visible, device-addressable root arena.
    ///
    /// Owned per executor slot rather than per builder: two executions can be recording at once, and a
    /// shared arena would let the later execution overwrite root data the earlier one's GPU work has
    /// not read yet. A slot's cursor is reset only after AcquireSlot has waited for that slot.
    struct RootArena
    {
        VkBuffer buffer = VK_NULL_HANDLE;  ///< Host-visible root buffer.
        GraphMemoryBlock allocation;       ///< The block owning its memory.
        std::byte* mapped = nullptr;       ///< Persistent mapping.
        VkDeviceAddress address = 0;       ///< Device address of offset 0.
        VkDeviceSize cursor = 0;           ///< Next free byte in this execution.
    };

    // A graph-owned transient's live interval, in execution order.
    //
    // Derived from first to last use. It is the input aliasing needs - two transients may share memory
    // exactly when their intervals do not overlap - and it is what makes the read-before-write check
    // below a statement about a range rather than about one node.
    struct TransientLiveRange
    {
        size_t firstUse = 0;
        size_t lastUse = 0;
    };

    /// One aliased transient's device-independent planning identity.
    ///
    /// Everything the memory plan depends on that the declaration and the execution order alone decide:
    /// no `VkBuffer`/`VkImage` is created to gather it. That is what lets `Build()` decide whether the
    /// arenas it already has still match before it destroys anything.
    struct TransientPlanInput
    {
        ResourceHandle handle;  ///< Declaration handle.
        /// Effective declaration: a graph-owned buffer the heap binds carries
        /// `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT` here even when the caller did not declare it (#337).
        ResourceDesc desc;
        TransientLiveRange liveRange;  ///< First/last execution-order use.
        uint64_t sharingDomain = 0;    ///< Exact Vulkan queue identity, one-based; 0 means no GPU use.
        bool canShareSlot = true;      ///< False when its uses span queues or it is host-written.
    };

    /// The previous slot occupant's last-use scope, seeded into a successor's first barrier at Execute (#366).
    struct AliasHandoverSource
    {
        VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_NONE;  ///< Previous occupant's last-use stages.
        VkAccessFlags2 access = 0;                                ///< Previous occupant's last-use access.
    };

    /// Content key for a descriptor-heap slot (B2b-2).
    ///
    /// Keyed on what the descriptor *says*, not on the resource handle: a repeated Build with the same
    /// resource hits, while a recreated resource at a new image/address misses even though its handle is
    /// unchanged. Image entries compare the view create info and layout, which includes the image handle,
    /// view type, format and subresource range - so two uses of one image over different mip/layer ranges
    /// are distinct descriptors (#404, M12b); buffer entries compare device address and the range.
    struct DescriptorKey
    {
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;  ///< Descriptor type.
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;     ///< Image layout, undefined for the others.
        VkDeviceAddress address = 0;                          ///< Buffer device address.
        VkDeviceSize size = 0;                                ///< Buffer range in bytes.
        VkImageViewCreateInfo view{};                         ///< Image view identity; unused by buffers.
        /// @param other Key to compare.
        /// @return True when both keys describe the same descriptor content.
        bool operator==(const DescriptorKey& other) const;
    };
    /// Hashes the fields `DescriptorKey::operator==` compares.
    struct DescriptorKeyHash
    {
        /// @param key Key to hash.
        /// @return Hash over the descriptor's content.
        std::size_t operator()(const DescriptorKey& key) const;
    };

    /// Identity of one rendered-attachment use for the "already written, so LOAD instead of CLEAR" set.
    ///
    /// Keyed by the subresource rectangle too: a node attaching two mips or layers of one image as separate
    /// attachments has two distinct first writes, and both must clear. A whole-image attachment uses the
    /// image's full range, so the key is identical to the handle-only key it replaced.
    struct AttachmentWriteKey
    {
        ResourceHandle handle;    ///< Image handle.
        uint32_t baseMip = 0;     ///< First mip level attached.
        uint32_t mipCount = 0;    ///< Mip levels attached.
        uint32_t baseLayer = 0;   ///< First array layer attached.
        uint32_t layerCount = 0;  ///< Array layers attached.
        /// @param other Key to compare.
        /// @return True when both keys name the same subresource rectangle of the same image.
        bool operator==(const AttachmentWriteKey& other) const = default;
    };
    /// Hashes the fields `AttachmentWriteKey::operator==` compares.
    struct AttachmentWriteKeyHash
    {
        /// @param key Key to hash.
        /// @return Hash over the key's fields.
        std::size_t operator()(const AttachmentWriteKey& key) const
        {
            std::size_t seed = std::hash<std::string>{}(key.handle);
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.baseMip));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.mipCount));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.baseLayer));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.layerCount));
            return seed;
        }
    };
    /// Set of rendered-attachment writes already cleared in this execution.
    using AttachmentWriteSet = std::unordered_set<AttachmentWriteKey, AttachmentWriteKeyHash>;

    /// Identity of a materialised per-subresource `VkImageView` for a graph-owned rendered attachment.
    ///
    /// The graph creates and owns these views through `IGraphResourceAllocator::CreateImageView` because a
    /// dynamic-rendering attachment needs a real `VkImageView`; the descriptor-heap path uses the view create
    /// info directly and needs none. Keyed on every field the create info is built from, so a recreated image
    /// at a new handle or a different range/format gets its own view.
    struct AttachmentViewKey
    {
        VkImage image = VK_NULL_HANDLE;                    ///< Image the view is created from.
        VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D;  ///< Derived view type.
        VkFormat format = VK_FORMAT_UNDEFINED;             ///< View format.
        VkImageViewCreateFlags flags = 0;                  ///< View create flags.
        VkComponentMapping components{};                   ///< Component swizzle.
        VkImageAspectFlags aspectMask = 0;                 ///< View aspect mask.
        uint32_t baseMipLevel = 0;                         ///< First mip level.
        uint32_t levelCount = 0;                           ///< Mip levels.
        uint32_t baseArrayLayer = 0;                       ///< First array layer.
        uint32_t layerCount = 0;                           ///< Array layers.
        /// @param other Key to compare.
        /// @return True when both keys identify the same view description.
        bool operator==(const AttachmentViewKey& other) const
        {
            return image == other.image && viewType == other.viewType && format == other.format &&
                   flags == other.flags && components.r == other.components.r && components.g == other.components.g &&
                   components.b == other.components.b && components.a == other.components.a &&
                   aspectMask == other.aspectMask && baseMipLevel == other.baseMipLevel &&
                   levelCount == other.levelCount && baseArrayLayer == other.baseArrayLayer &&
                   layerCount == other.layerCount;
        }
    };
    /// Hashes the fields `AttachmentViewKey::operator==` compares.
    struct AttachmentViewKeyHash
    {
        /// @param key Key to hash.
        /// @return Hash over the view description.
        std::size_t operator()(const AttachmentViewKey& key) const
        {
            std::size_t seed = std::hash<uint64_t>{}(reinterpret_cast<uint64_t>(key.image));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(static_cast<uint32_t>(key.viewType)));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(static_cast<uint32_t>(key.format)));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.flags));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.components.r));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.components.g));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.components.b));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.components.a));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.aspectMask));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.baseMipLevel));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.levelCount));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.baseArrayLayer));
            seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.layerCount));
            return seed;
        }
    };

    /// Typed descriptor-heap regions the graph binds a resource into. Samplers are not graph-bound, and
    /// acceleration structures are bound through root data rather than a heap slot (M5, #399).
    enum class HeapRegion : uint8_t
    {
        Image,
        Buffer,
        Count,
    };

    /// One resource use's descriptor identity. Built by one function so `Build()`'s capacity ledger,
    /// static acquisition and per-execution acquisition agree on what is bound, its key and its region.
    struct HeapDescriptorSpec
    {
        VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;  ///< Descriptor type to write.
        DescriptorKey key;                                    ///< Content key for the static cache.
        HeapRegion region = HeapRegion::Buffer;               ///< Heap region the descriptor lives in.
    };

    /// One in-flight slot's timestamp query pools, one per queue that can timestamp, sized to the layout
    /// of the execution that recorded into them.
    struct TimingSlotState
    {
        std::unique_ptr<TimestampQueryPool> graphicsPool;  ///< Graphics queue pool, when that queue is timed.
        std::unique_ptr<TimestampQueryPool> computePool;   ///< Compute queue pool, when that queue is timed.
        std::unique_ptr<TimestampQueryPool> transferPool;  ///< Transfer queue pool, when that queue is timed.
        uint32_t graphicsQueries = 0;                      ///< Queries in `graphicsPool`; 0 when absent.
        uint32_t computeQueries = 0;                       ///< Queries in `computePool`; 0 when absent.
        uint32_t transferQueries = 0;                      ///< Queries in `transferPool`; 0 when absent.
    };

    /// What the previous execution released for a resource whose ownership crosses families between
    /// executions, so the next execution's first use can acquire it. Held per resource for persistent and
    /// imported resources, and per in-flight slot for transients (whose instances are per slot).
    struct PendingCrossExecutionAcquire
    {
        uint32_t producerFamily = VK_QUEUE_FAMILY_IGNORED;  ///< Family that recorded the release.
        uint32_t consumerFamily = VK_QUEUE_FAMILY_IGNORED;  ///< Family the next execution's first use runs in.
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;   ///< Image layout at the end of the previous execution.
        bool bHasLayout = false;                            ///< True for image resources; buffers ignore layout.
    };

    /// One execution whose timings are waiting to be read back and delivered, in execution order.
    struct PendingTiming
    {
        uint64_t execution = 0;                     ///< Execution counter the trace is labelled with.
        uint32_t slot = 0;                          ///< In-flight slot whose query pools hold the raw results.
        RenderGraphTrace trace;                     ///< Structural record captured at submit.
        TraceTimingLayout layout;                   ///< Query positions in the pools for this execution.
        std::vector<TraceTimestampSample> samples;  ///< Flat results, in layout order; filled by the readback.
        bool bCalibrated = false;                   ///< True when a calibration sample succeeded for this execution.
        bool bRead = false;                         ///< True once `samples` was read from the slot's pools.
    };

    /// One imported acceleration structure an execution reads or writes, as its in-flight guard sees it.
    ///
    /// The identity is the structure handle and device address captured when the execution was recorded, not
    /// the import name: a handle re-imported to a second structure between executions must not be mistaken for
    /// the first, and two names pointing at one structure must be recognised as the same target.
    struct AccelerationStructureExecutionUse
    {
        ResourceHandle name;                                 ///< Import handle the node declared, for diagnostics.
        VkAccelerationStructureKHR handle = VK_NULL_HANDLE;  ///< Structure identity at record time.
        VkDeviceAddress address = 0;                         ///< Structure address at record time.
        bool bWritten = false;                               ///< True when the node declares ACCEL_STRUCTURE WRITE.
        std::string nodeName;                                ///< Node that declared the use, for diagnostics.
    };

    /// The acceleration-structure identity captured when its handle was imported.
    ///
    /// An in-place refit keeps every field; a recreated structure changes at least one, so the graph requires a
    /// re-import before it will use the new identity. Without this snapshot an accessor mutated in place would
    /// silently change the address the root data carries and the backing buffer the barriers name.
    struct ImportedAccelerationStructureIdentity
    {
        VkAccelerationStructureKHR handle = VK_NULL_HANDLE;  ///< Imported structure handle.
        VkDeviceAddress address = 0;                         ///< Imported structure device address.
        VkBuffer backingBuffer = VK_NULL_HANDLE;             ///< Imported backing buffer.
        VkBufferUsageFlags backingUsage = 0;                 ///< Imported backing-buffer usage flags.
    };

    /// One in-flight slot's complete copy of the graph's transients.
    ///
    /// The plan is shared; the storage is not. Each slot owns its own unbound-then-bound buffers and
    /// images, its own views, and its own aliasing blocks, so two executions that write the same handle
    /// write different memory. The maps are keyed by handle so `ResolveResource` can find the current
    /// slot's instance, and the resources are destroyed before the blocks are freed because a block
    /// cannot be released while something is still bound to it.
    struct TransientSlotStorage
    {
        std::unordered_map<ResourceHandle, std::unique_ptr<TransientBufferResource>> buffers;  ///< Transient buffers.
        std::unordered_map<ResourceHandle, std::unique_ptr<TransientImageResource>> images;    ///< Transient images.
        std::vector<GraphMemoryBlock> blocks;  ///< This slot's aliasing blocks, freed after its resources.
        TransientSlotStorage() = default;
        /// The maps own their resources, so the struct is move-only. Saying so explicitly is load-bearing on
        /// MSVC: `std::unordered_map` declares its copy constructor unconditionally and without `noexcept` on
        /// its move constructor, so `is_copy_constructible_v` reports *true* for any struct that merely
        /// contains one. `std::vector::_Reallocate` then picks its copy branch over the move branch and
        /// instantiates the deleted copy of the mapped `unique_ptr`, failing to compile `resize()` below.
        /// Deleting the copy operations makes the trait tell the truth and the vector take the move branch.
        TransientSlotStorage(const TransientSlotStorage&) = delete;
        /// Copy assignment is deleted for the same reason; use move assignment instead.
        /// @return Nothing; this overload is deleted.
        TransientSlotStorage& operator=(const TransientSlotStorage&) = delete;
        /// @param other Storage to take over.
        TransientSlotStorage(TransientSlotStorage&& other) = default;
        /// @param other Storage to take over.
        /// @return This storage, holding `other`'s resources and blocks.
        TransientSlotStorage& operator=(TransientSlotStorage&& other) = default;
    };

    // ── Construction and teardown ───────────────────────────────────────────
    /// @param services     Device, allocator and descriptor heap the graph uses.
    /// @param inFlightCount Number of executions that may be in flight.
    Impl(const RenderGraphServices& services, uint32_t inFlightCount);
    /// @param renderDevice  Device whose VMA-backed allocator the graph creates.
    /// @param inFlightCount Number of executions that may be in flight.
    Impl(VkRenderDevice* renderDevice, uint32_t inFlightCount);
    ~Impl();

    /// Finish construction: create the owned descriptor heap when the device supports one, validate the
    /// injected caches and read the device limits. Shared by both constructors.
    void Initialise();

    // ── Public API implementations, forwarded by RenderGraphBuilder ─────────
    void WaitIdle();
    void ReleaseCachedDeviceObjects();
    /// @param handle Resource handle.
    /// @param desc   Allocation description.
    void AddResource(const ResourceHandle& handle, ResourceDesc desc);
    /// @param handle        Resource handle.
    /// @param resource      Imported resource.
    /// @param currentLayout Its layout before an execution begins.
    void ImportResource(const ResourceHandle& handle, IGraphResource* resource, VkImageLayout currentLayout);
    /// @param handle Resource handle.
    /// @return The allocation description, if any.
    std::optional<ResourceDesc> GetResourceDesc(const ResourceHandle& handle) const;
    /// @param handle Resource handle.
    /// @return The resolved resource as a mutable pointer, or nullptr.
    IGraphResource* ResolveResource(const ResourceHandle& handle) const;
    /// @param nodeCreateInfo Node declaration.
    void AddNode(const RenderGraphNodeCreateInfo& nodeCreateInfo);
    /// @param fromNode Node that runs first.
    /// @param toNode   Node that runs after it.
    void AddDependency(const std::string& fromNode, const std::string& toNode);
    void Build();
    void Execute();
    /// @param info External semaphores for this execution.
    void Execute(const RenderGraphExecuteInfo& info);
    /// @param sink Timing sink; an empty function disables timing for later executions.
    void SetTimingSink(std::function<void(RenderGraphTrace)> sink);
    /// @return How many completed timing traces were delivered by this poll.
    std::size_t PollTimings();
    /// @return The node names in dependency (topological) order.
    std::vector<std::string> GetExecutionOrder() const;
    /// @return A Mermaid `flowchart LR` document.
    std::string ToMermaid() const;
    /// @return A DOT document.
    std::string ToDot() const;

    // ── Build helpers ───────────────────────────────────────────────────────
    /// @param rgn Node to compile.
    /// @return The compiled node.
    CompiledRenderGraphNode CompileRenderGraphNode(const RenderGraphNode& rgn);
    /// Create the root arena for `slot` on first use; it is host-visible and device-addressable.
    void EnsureRootArena(uint32_t slot);
    /// @param size      Bytes wanted.
    /// @param alignment Alignment the bytes need.
    /// @return A slice of the current execution's root arena, or throw when it does not fit.
    RenderGraphRootSlice AllocateRoot(size_t size, size_t alignment);

    // Build a ray tracing pipeline + shader binding table for a RAY_TRACING node.
    /// @param rgn           Compiled node to fill in. When `rgn.pipeline` is already set (a cache hit),
    ///                      only the per-node shader binding table is rebuilt.
    /// @param logicalNode   Node declaration it was compiled from.
    /// @param shaderModules Shader modules for the RT stages.
    void BuildRayTracingPipeline(CompiledRenderGraphNode& rgn, const RenderGraphNode& logicalNode,
                                 const std::vector<VkShaderModule>& shaderModules);

    /// The compiled plan as a diagram graph: segments, and the edges that force their order.
    /// @return Segments and labelled edges, from what `Build()` compiled.
    RenderGraph::TraceGraph BuildPlanGraph() const;

    /// Device and topology, as a trace records them. Read once per traced execution, never from the graph itself.
    /// @return The scope a trace produced now should carry.
    TraceScope BuildTraceScope() const;

    /// Record a node's barriers into its segment's command buffer.
    /// @param cmdBuf       Command buffer the node's barriers are emitted into.
    /// @param resourceUses The node's uses, in declaration order.
    /// @param queueFamily  Family the node is recorded on; decides whether a handover is needed.
    /// @param pObserver    Optional observer told about each use's barriers, with the resource it belongs to.
    void RecordBarriers(VkCommandBuffer cmdBuf, const std::vector<ResolvedResourceUse>& resourceUses,
                        uint32_t queueFamily, BarrierObserver* pObserver = nullptr);

    /// Read a pending execution's query results out of its slot's timestamp pools.
    /// @param pending Entry whose `samples` is filled and `bRead` set.
    void ReadPendingTiming(PendingTiming& pending);
    /// Read the unread pending entry for `slot`, whose previous execution has completed.
    /// @param slot In-flight slot about to be recorded into again.
    void ReadPendingTimingForSlot(uint32_t slot);
    /// Create, recreate or release the slot's timestamp query pools to match `layout`.
    /// @param slot In-flight slot whose previous execution has completed.
    /// @param layout Layout of the execution about to be recorded.
    /// @param bTiming False to release every pool (timing is off for this execution).
    void EnsureTimingPools(uint32_t slot, const TraceTimingLayout& layout, bool bTiming);

    // Stage bits the device enables. `ResourceUseResolver`'s table names a union of every stage that can
    // touch a resource; a stage whose feature the device does not enable may not appear in a barrier mask
    // at all (VUID-VkImageMemoryBarrier2-dstStageMask-07946), so the barrier masks are filtered by this.
    VkPipelineStageFlags2 SupportedStages() const;

    /// Emit the post-node transition to `PRESENT_SRC_KHR` for a node's present targets.
    ///
    /// Present is the one layout whose consumer is outside the graph, so its barrier cannot be emitted at
    /// the start of a consumer the way every other use's is. This runs after the node's render pass.
    /// @param cmdBuf       Command buffer being recorded.
    /// @param resourceUses The node's uses; the `PRESENT` ones are transitioned.
    void RecordPresentTransition(VkCommandBuffer cmdBuf, const std::vector<ResolvedResourceUse>& resourceUses);

    // Emit queue-family ownership transfer barriers for resources crossing queues.
    /// @param cmdBuf         Command buffer the release barrier is emitted into.
    /// @param srcQueueFamily Family releasing ownership.
    /// @param dstQueueFamily Family taking it.
    /// @param bAcquire       True for the acquire half, which only records pending state.
    /// @param handles        Resources being handed over.
    /// @param pObserver      Optional observer told about each release barrier, with the resource it belongs to.
    void RecordQueueTransferBarriers(VkCommandBuffer cmdBuf, uint32_t srcQueueFamily, uint32_t dstQueueFamily,
                                     bool bAcquire, const std::vector<ResourceHandle>& handles,
                                     BarrierObserver* pObserver = nullptr);

    // Queue routing. `GetQueueKey` (which node runs where) lives with the execution plan in
    // RenderGraphExecutionPlan.h; these resolve a queue key against this device. Submission itself
    // - queues, handover semaphores, waiting - belongs to RenderGraphExecutor.
    /// @param type Queue type.
    /// @return The queue family index for it.
    uint32_t GetQueueFamilyForType(QueueType type) const;
    /// @return The device's queue families.
    RenderGraphQueueFamilies GetQueueFamilies() const;

    // Auto wraps a graphics node's work in vkCmdBeginRendering/vkCmdEndRendering.
    /// @param cmdBuf           Command buffer being recorded.
    /// @param rgn              Compiled node.
    /// @param ctx              Node context handed to the callback.
    /// @param alreadyWritten   Resources already written by this node.
    /// @param colorAttachments Colour attachments gathered so far.
    /// @param clearValues      Clear values gathered so far.
    /// @return True when a render pass was begun.
    bool BeginRendering(VkCommandBuffer cmdBuf, const CompiledRenderGraphNode& rgn, RenderGraphNodeContext& ctx,
                        AttachmentWriteSet& alreadyWritten, std::vector<VkRenderingAttachmentInfo>& colorAttachments,
                        std::vector<VkClearValue>& clearValues);

    // Derive every graph-owned transient's live range and reject a read that no write precedes.
    //
    // A transient promises content from its first write to its last read *within one execution*, so a
    // read with nothing writing it first is a declaration error. Without the check it silently reads
    // whatever the memory holds: the first reader's barrier moves an image out of
    // VK_IMAGE_LAYOUT_UNDEFINED, and a transition from UNDEFINED discards contents rather than keeping
    // them. `Persistent` and `Imported` are exempt because their content is not this execution's to
    // produce - which is what declaring either of them means.
    /// @param executionOrder Node order to derive the ranges from.
    void ValidateTransientLifetimes(const std::vector<std::string>& executionOrder);

    /// Resolve the mip-level and array-layer counts a handle reports, preferring an import over a declaration.
    ///
    /// Imports win over declarations, matching `ResolveResource`. A handle that names neither, or an import
    /// that is not an image, answers `{1, 1}` - the fallback the attachment-shape check has always used when
    /// it cannot see image counts.
    ///
    /// @param handle Resource handle to look up.
    /// @return Mip level count and array layer count.
    std::pair<uint32_t, uint32_t> ResolveImageMipAndLayerCounts(const ResourceHandle& handle) const;

    /// Resolve the image format a handle declares or an import reports, preferring the import.
    /// @param handle Image handle to look up.
    /// @return The image's format, or `VK_FORMAT_UNDEFINED` when it cannot be resolved.
    VkFormat ResolveImageFormat(const ResourceHandle& handle) const;

    /// Resolve the base extent an image handle declares or an import reports, preferring the import.
    /// @param handle Image handle to look up.
    /// @return The image's base extent, or `{0, 0}` when it cannot be resolved.
    VkExtent2D ResolveImageExtent(const ResourceHandle& handle) const;

    /// Resolve the sample count an image handle declares or an import reports, preferring the import.
    /// @param handle Image handle to look up.
    /// @return The image's sample count; `VK_SAMPLE_COUNT_1_BIT` when the handle names no image.
    VkSampleCountFlagBits ResolveImageSampleCount(const ResourceHandle& handle) const;

    /// Validate every image subresource range in one node against the image's current mip/layer counts.
    ///
    /// Also rejects a range on a non-image and a partial range whose image's whole-image view cannot yield a
    /// per-subresource view (a view type other than 2D or 2D-array). Called at `AddNode` before the extent
    /// check, at `Build` before allocation, and at `Execute` before recording, so a changed declaration or a
    /// re-pointed import is reported by name.
    ///
    /// @param nodeName Node whose uses are checked, named in the error.
    /// @param uses     The node's resolved uses.
    /// @throws std::runtime_error if a use sets `imageRange` on a non-image, or the range is empty or outside
    ///         the image's mip-level or array-layer count.
    void ValidateNodeImageSubresourceRanges(const std::string& nodeName,
                                            const std::vector<ResolvedResourceUse>& uses) const;

    /// Validate every rendered-attachment use in one node.
    ///
    /// M12b allows a graph-owned multi-mip or multi-layer image to be attached when its use declares an
    /// `imageRange` selecting exactly one mip level and one array layer; the graph attaches a per-use view of
    /// that rectangle. Without a range the graph attaches the image's whole-image view, so the image must
    /// declare one mip level and one array layer, and an imported image's attachment still has to be a
    /// single-mip single-layer image because the graph does not create views on caller-owned images.
    ///
    /// Called at `AddNode` for the declaration, at `Build` before allocation so a changed declaration or a
    /// re-pointed import is caught before anything is created, and at `Execute` before recording so an
    /// import re-pointed between executions without a rebuild is still rejected by name.
    ///
    /// @param nodeName Node whose uses are checked, named in the error.
    /// @param uses     The node's resolved uses.
    /// @throws std::runtime_error if an attachment use's effective range does not cover exactly one mip
    ///         level and one array layer, or if it needs a per-use view on an imported image.
    void ValidateNodeAttachmentImageShapes(const std::string& nodeName,
                                           const std::vector<ResolvedResourceUse>& uses) const;

    /// Return the common sample count of a node's rendered attachments, or nothing when it renders to none.
    ///
    /// A dynamic-rendering instance requires every colour, depth and stencil attachment to share one sample
    /// count (`VUID-VkRenderingInfo-multisampledRenderToSingleSampled-06857`); the sample count is read from
    /// the declared image or the currently imported one, so a re-pointed import is seen.
    /// @param nodeName Node whose uses are checked, named in the error.
    /// @param uses     The node's resolved uses.
    /// @return The common sample count, or nothing when the node has no rendered attachment.
    /// @throws std::runtime_error if two rendered attachments of the node disagree.
    std::optional<VkSampleCountFlagBits> CommonAttachmentSampleCount(
        const std::string& nodeName, const std::vector<ResolvedResourceUse>& uses) const;

    /// Validate the rendered attachments' sample counts and their match with the graphics pipeline.
    ///
    /// @param nodeName           Node whose uses are checked, named in the error.
    /// @param uses               The node's resolved uses.
    /// @param pipelineSampleCount `PSODesc::multisampleState.sampleCount` for a node that builds a graphics
    ///                           pipeline, or nothing for a shaderless/non-graphics node.
    /// @param expectedSampleCount The compiled node's expected sample count at `Execute()`, or nothing at
    ///                           `Build()` where the declaration is authoritative.
    /// @throws std::runtime_error if the rendered attachments disagree with each other or with the pipeline
    ///         or compiled expectation; the message names the node, the attachments and their counts.
    void ValidateNodeAttachmentSampleCounts(const std::string& nodeName, const std::vector<ResolvedResourceUse>& uses,
                                            std::optional<uint8_t> pipelineSampleCount,
                                            std::optional<VkSampleCountFlagBits> expectedSampleCount) const;

    /// Validate each rendered attachment's format and sample count against the device's format properties.
    ///
    /// Complements `ValidateImageDeclarationSampleSupport` for imported attachments, whose creation the graph
    /// cannot see: the graph asks `vkGetPhysicalDeviceImageFormatProperties2` for the attachment role's usage
    /// and the sample count `IGraphImage::GetImageSampleCount()` reports, so a re-pointed or misreported import
    /// that the device cannot render is rejected by name.
    /// @param nodeName Node whose uses are checked, named in the error.
    /// @param uses     The node's resolved uses.
    /// @throws std::runtime_error if a rendered attachment's format/sample count is unsupported for its role.
    void ValidateNodeAttachmentSampleSupport(const std::string& nodeName,
                                             const std::vector<ResolvedResourceUse>& uses) const;

    /// Validate every resolve pairing of a node for compatibility and, at `Build()`, device support.
    ///
    /// Checks the pairing's sample counts (source multisampled, target single-sampled), format and effective
    /// extent, target attachment usage bit, colour integer/non-integer resolve mode, and the device's depth
    /// and stencil resolve modes with the `independentResolve`/`independentResolveNone` rules. Also rejects a
    /// `RESOLVE_ATTACHMENT` use with no pairing and a pairing whose source or target use is missing.
    ///
    /// @param nodeName           Node whose uses are checked, named in the error.
    /// @param uses               The node's resolved uses.
    /// @param resolveAttachments The node's declared resolve pairings.
    /// @param bCheckDeviceSupport True at `Build()`/`Execute()` to also query the device's format/sample
    ///                           support for the source and target; false to check only compatibility.
    /// @throws std::runtime_error if a pairing is incompatible or unsupported by the device.
    void ValidateNodeResolveAttachments(const std::string& nodeName, const std::vector<ResolvedResourceUse>& uses,
                                        const std::vector<ResolveAttachment>& resolveAttachments,
                                        bool bCheckDeviceSupport) const;

    /// Validate every graph-owned image declaration's format, usage and sample count against the device.
    ///
    /// Queries `vkGetPhysicalDeviceImageFormatProperties2` for the usage flags the image is actually created
    /// with (including the persistent path's `SAMPLED_BIT`), so an unsupported format/sample combination fails
    /// at `Build()` naming the resource, format, usage and sample count rather than at `vkCreateImage`.
    /// @throws std::runtime_error if the device does not support the declared format/sample combination.
    void ValidateImageDeclarationSampleSupport() const;

    /// Return the view a rendered-attachment use attaches.
    ///
    /// A whole-image use (or an explicit range covering the whole image) attaches the image's own
    /// whole-image view, exactly as before M12b. A partial range on a graph-owned image materialises and
    /// caches a `VkImageView` from `ResolveImageUseViewCreateInfo` through the injected allocator; the view
    /// belongs to the graph and is destroyed when its image goes away, or with the builder.
    ///
    /// @param nodeName Node declaring the attachment, named in the error.
    /// @param use      The attachment use; its range must already be validated.
    /// @param image    The resolved image.
    /// @return The view to place in `VkRenderingAttachmentInfo::imageView`.
    /// @throws std::runtime_error if the use needs a per-subresource view on an imported image, or the image
    ///         is otherwise not graph-owned.
    VkImageView ResolveAttachmentView(const std::string& nodeName, const ResolvedResourceUse& use,
                                      const IGraphImage& image);

    /// Destroy every cached per-subresource attachment view created from `image`.
    /// @param image Image whose views are no longer referenced; the GPU must be idle.
    void DestroyAttachmentViewsForImage(VkImage image);
    /// Destroy every cached per-subresource attachment view. The GPU must be idle.
    void DestroyAllAttachmentViews();

    /// Validate every acceleration-structure use in one node (#399).
    ///
    /// The graph binds an acceleration structure through a root-data device address and barriers its
    /// backing buffer, so an imported structure must resolve to an acceleration structure with a non-null
    /// handle and backing buffer and a non-zero, 256-byte-aligned device address. Checked at `Build` and
    /// before recording each node at `Execute`, so an absent, half-initialised or re-pointed-invalid
    /// structure is a named error rather than a zero-hit trace or a null-handle barrier.
    /// @param nodeName Node whose uses are checked, named in the error.
    /// @param uses     The node's resolved uses.
    /// @throws std::runtime_error if an acceleration-structure use does not resolve, resolves to a
    ///         different resource kind, or names a structure whose handle, backing buffer or device
    ///         address is missing, zero or misaligned.
    void ValidateNodeAccelerationStructures(const std::string& nodeName,
                                            const std::vector<ResolvedResourceUse>& uses) const;

    /// Collect the acceleration structures one execution reads or writes, in node order (#400).
    ///
    /// @param nodes Compiled nodes of the graph, in execution order.
    /// @return One entry per AS use; the empty vector when the graph declares none.
    std::vector<AccelerationStructureExecutionUse> CollectAccelerationStructureUses(
        const std::vector<CompiledRenderGraphNode>& nodes) const;
    /// Reject a rebuild/refit (or a read that races a rebuild) while another in-flight slot uses the same
    /// structure (#400).
    ///
    /// A structure may be shared read-only across in-flight executions; any overlap involving a write is a
    /// cross-execution hazard the graph's barriers cannot express, because they are recorded per execution.
    /// @param currentSlot Slot this execution was assigned; its previous work has already completed.
    /// @param currentUses Structures this execution will use.
    /// @throws std::runtime_error if a structure this execution writes, or reads, is in a still-in-flight slot
    ///         with a write or read that conflicts, naming the node, resource and slot.
    void ValidateAccelerationStructureInFlightUses(
        uint32_t currentSlot, const std::vector<AccelerationStructureExecutionUse>& currentUses) const;
    /// Record the structures an execution submitted into its slot, replacing the slot's previous entry (#400).
    /// @param slot  Slot assigned to the execution.
    /// @param uses  Structures it submitted; empty clears the slot.
    void RecordAccelerationStructureInFlightUses(uint32_t slot, std::vector<AccelerationStructureExecutionUse> uses);

    /// @param executionOrder Node order used to derive live ranges and queue-family domains.
    /// @return Every used aliased transient's planning identity, sorted by handle so the key and the
    ///         plan are deterministic.
    std::vector<TransientPlanInput> GatherTransientPlanInputs(const std::vector<std::string>& executionOrder) const;
    /// @param inputs Output of `GatherTransientPlanInputs`.
    /// @return A byte-string identity for the arena layout those inputs describe. Equal keys mean an
    ///         unchanged plan, so a repeated `Build()` may keep the existing arenas.
    std::string MakeTransientPlanKey(const std::vector<TransientPlanInput>& inputs) const;

    /// Create one slot's unbound resources from `inputs`, and optionally the planner requests (which
    /// need the device-queried requirements).
    /// @param inputs    Planning identity of every used aliased transient.
    /// @param pRequests When non-null, filled with one request per resource for `PlanTransientMemory`.
    /// @return The slot's resources, unbound; the caller allocates blocks and binds them.
    TransientSlotStorage CreateTransientSlotStorage(const std::vector<TransientPlanInput>& inputs,
                                                    std::vector<TransientMemoryRequest>* pRequests);
    /// Allocate `m_transientMemoryPlan`'s blocks for one slot and bind that slot's resources into them.
    /// @param storage Slot whose resources are bound; the new blocks are appended to it.
    void AllocateAndBindTransientBlocks(TransientSlotStorage& storage);

    /// Create the per-slot transient arenas for `planKey`, or keep the existing ones when it matches.
    /// The caller guarantees no execution is in flight when the key differs.
    /// @param inputs  Planning identity of every used aliased transient.
    /// @param planKey This build's identity; compared with `m_transientPlanKey`.
    void BuildAliasedTransients(const std::vector<TransientPlanInput>& inputs, const std::string& planKey);
    /// For every aliased transient with a predecessor, gather the predecessor's last-use scope (#366).
    /// @param executionOrder Node order, used to find each predecessor's last use.
    /// @return Hand-over source per successor handle.
    std::unordered_map<ResourceHandle, AliasHandoverSource> GatherAliasHandoverSources(
        const std::vector<std::string>& executionOrder) const;
    /// Destroy every slot's transient resources and then free its blocks. The caller must have drained
    /// every execution: a block freed under in-flight work is a use-after-free. Safe to call repeatedly.
    void DestroyAliasedTransients();

    /// Resolve a handle against one execution slot's transients, or the graph-owned resources when it
    /// has none.
    /// @param slot   In-flight slot whose instance is wanted.
    /// @param handle Resource handle.
    /// @return The slot's instance, another owner's resource, or nullptr.
    IGraphResource* ResolveResourceForSlot(uint32_t slot, const ResourceHandle& handle) const;
    /// @param handle Resource handle.
    /// @return True when the handle is bound per execution (an import, or a graph-owned transient) and
    ///         therefore cannot use a build-time static descriptor.
    bool IsPerExecutionResource(const ResourceHandle& handle) const;
    /// @param handle Resource handle.
    /// @return True when the handle names a resource imported through `ImportResource`.
    bool IsImportedResource(const ResourceHandle& handle) const;
    /// @param node A declared node.
    /// @return True when compiling the node loads a shader reflection and therefore binds the heap
    ///         descriptors its uses declare. A node with no shader gets no pipeline and no descriptors.
    static bool NodeUsesHeap(const RenderGraphNode& node);
    /// @param region Heap region.
    /// @return Lower-case region name used in Build and runtime diagnostics.
    static const char* HeapRegionName(HeapRegion region);
    /// @param region Heap region.
    /// @return `DescriptorHeapService::Config` field naming that region's static capacity.
    static const char* HeapRegionStaticCapacityField(HeapRegion region);
    /// @param config  Heap service configuration.
    /// @param region  Heap region.
    /// @return Configured static slot capacity for that region.
    static uint32_t HeapRegionStaticCapacity(const DescriptorHeapService::Config& config, HeapRegion region);
    /// @param type Descriptor type.
    /// @return Heap region a descriptor of that type is written to, or nothing for types the graph does
    ///         not acquire.
    static std::optional<HeapRegion> HeapRegionOfDescriptorType(VkDescriptorType type);
    /// @param use  A resource use.
    /// @param kind The resource's kind.
    /// @return The region Execute acquires a ring slot in for this use, or nothing when the use binds no
    ///         heap descriptor (or the kind disagrees).
    static std::optional<HeapRegion> HeapRegionForUse(const ResolvedResourceUse& use, ResourceKind kind);
    /// Build the descriptor identity for one use and resource, or nothing when the use binds no heap
    /// descriptor (or the resource kind disagrees). Shared by Build's capacity ledger, static acquisition
    /// and per-execution acquisition.
    /// @param use      A resolved use of a resource.
    /// @param pResource Resolved resource, or nullptr.
    /// @return The descriptor type, content key and region, or nothing.
    std::optional<HeapDescriptorSpec> DescribeHeapDescriptor(const ResolvedResourceUse& use,
                                                             const IGraphResource* pResource) const;
    /// Write a descriptor described by `spec` to the heap service.
    /// @param spec   Descriptor identity from `DescribeHeapDescriptor`.
    /// @param bRing  True to allocate from the current execution's ring, false for a static slot.
    /// @return The acquired slot.
    DescriptorSlot AcquireHeapDescriptor(const HeapDescriptorSpec& spec, bool bRing = false) const;
    /// Validate one heap-bound buffer use and return its effective range.
    ///
    /// Checks the imported-buffer device-address requirement, the declared range against the buffer's size
    /// and this device's offset alignment, and the range against the device's descriptor range limit. The
    /// graph neither clamps nor splits a range (#339); the failure names the node, resource, size and limit.
    /// @param nodeName         Node declaring the use, named in messages.
    /// @param handle           Resource handle, named in messages.
    /// @param use              The buffer use.
    /// @param bufferSize       Size of the buffer the range is checked against.
    /// @param bufferUsage      Creation usage flags of the buffer when known.
    /// @param bRequireAddressBit True when the buffer's usage cannot be augmented and must already carry
    ///                         `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT` (an imported buffer).
    /// @return Effective offset and size in bytes.
    std::pair<VkDeviceSize, VkDeviceSize> ValidateHeapBufferUse(const std::string& nodeName,
                                                                const ResourceHandle& handle,
                                                                const ResolvedResourceUse& use, uint64_t bufferSize,
                                                                VkBufferUsageFlags bufferUsage,
                                                                bool bRequireAddressBit) const;
    /// Preflight the graph's heap requirements before anything is allocated: graph-owned buffers the heap
    /// binds are recorded so their allocation gains the device-address bit, imported buffers are required
    /// to carry it, and every heap-bound buffer range is validated against its buffer and the device's
    /// descriptor range limits. Fills `m_heapBoundBufferHandles`.
    /// @param executionOrder Node order, for deterministic first-error reporting.
    void ValidateHeapBufferRequirements(const std::vector<std::string>& executionOrder);
    /// Check the per-execution ring requirement against the configured `Config::ringSlots`, naming the
    /// region, the number needed and the configured capacity. Runs before anything is allocated.
    /// @param executionOrder Node order.
    void ValidateHeapRingCapacity(const std::vector<std::string>& executionOrder) const;
    /// Check the static descriptor requirement (slots already cached plus new descriptors the graph needs)
    /// against the configured region capacities, naming both counts. Runs after resources are allocated
    /// and before any static descriptor is acquired.
    /// @param executionOrder Node order.
    void ValidateHeapStaticCapacity(const std::vector<std::string>& executionOrder) const;

    /// Throw when a node callback returned with a graph-owned transient still host-mapped.
    ///
    /// A transient buffer is mapped through its aliasing block, so the pointer is valid only while no
    /// other transient shares its slot. The live range promises that for the node whose use declared the
    /// resource and nothing beyond it, which is why the mapping must be released before the callback
    /// returns: a later node may be bound to the same bytes. Nothing enforced that, and a leaked pointer
    /// is a silent overwrite rather than an error, so this runs at every node boundary and names both the
    /// node and the resource.
    ///
    /// Cost is one `IsMapped()` scan of the graph's aliased buffers per node - O(nodes x transient
    /// buffers) per execution, and transient buffers are the only graph-owned resources that can be
    /// mapped.
    /// @param nodeName Node whose callback just returned, named in the error.
    void EnsureMappingsReleased(const std::string& nodeName) const;

    /// Load a shader through the injected `ShaderCache` when there is one, otherwise through the
    /// per-builder manager. AddNode and CompileRenderGraphNode both go through these two helpers so the
    /// load and the resolve cannot disagree about which cache the key belongs to.
    /// @param shaderName Shader name without the `.spv` suffix.
    /// @param validator Optional reflection validator run before the module is created; see
    ///        `ShaderReflectionValidator`.
    /// @return The loaded shader's identity, or `std::nullopt` when it could not be loaded.
    std::optional<ShaderAssetKey> LoadShaderAsset(const std::string& shaderName,
                                                  const ShaderReflectionValidator& validator = {});
    /// The shader source both load paths are given: the host's provider, or the graph's default file
    /// source (`shaders/<name>.spv`) when the host supplied none.
    /// @return The provider; valid for the lifetime of the builder.
    const IShaderSourceProvider& ShaderSource() const;
    /// @param key Key returned by the matching `LoadShaderAsset` call.
    /// @return The module, words and reflection, or nullptr when the key is unknown.
    const ShaderAsset* ResolveShaderAsset(const ShaderAssetKey& key) const;

    /// Release every cached static slot; only after the GPU is known idle.
    void ReleaseCachedDescriptors();
    /// Destroy every pipeline in the per-builder fallback cache; only after the GPU is known idle.
    /// Entries in an injected shared cache are never touched by this.
    void DestroyCachedPipelines();

    // ── State ───────────────────────────────────────────────────────────────
    // Live ranges from the last `Build()`, keyed by handle. Nothing reads this until aliasing lands;
    // it is kept because re-deriving it later would mean re-walking the order for a fact this pass
    // already computed.
    std::unordered_map<ResourceHandle, TransientLiveRange> m_transientLiveRanges;

    // Tracked resource access state for barrier generation between nodes. The derivation lives in
    // RenderGraphBarrier.h, as a free function, so the masks can be tested without a device. For an image
    // tracked per subresource this is the whole-image fallback state and the initial seed; the live state is
    // in `m_imageSubresourceStates`.
    std::unordered_map<ResourceHandle, BarrierPriorState> m_resourceAccessStates;
    /// Per-subresource image state for one execution (#404, M12b): images whose uses address mip/layer ranges
    /// are tracked by disjoint rectangular partitions here, so disjoint ranges do not barrier each other.
    SubresourceStateMap m_imageSubresourceStates;
    /// Handles whose uses stay on the whole-image fallback even when they declare an image range: both ends of
    /// every transient aliasing hand-over, and every resource the execution plan hands across a queue family.
    /// Host writes set the same fallback on the state itself (`ApplyHostWrites`).
    std::unordered_set<ResourceHandle> m_wholeImageFallbackHandles;
    /// Per-subresource attachment views the graph created on graph-owned images, keyed by their description;
    /// destroyed when the image is torn down, when `ReleaseCachedDeviceObjects()` runs, or with the builder.
    std::unordered_map<AttachmentViewKey, VkImageView, AttachmentViewKeyHash> m_attachmentViews;
    /// The previous slot occupant's last-use scope for each aliased transient, computed at Build and seeded into
    /// `m_resourceAccessStates` at Execute so the successor's first barrier waits for it (#366).
    std::unordered_map<ResourceHandle, AliasHandoverSource> m_aliasHandoverSources;
    /// Pending cross-execution acquires for non-transient resources (Persistent and Imported), keyed by
    /// handle. A resource whose first and last uses are in different families is released at its last use
    /// and acquired at the next execution's first use; the map survives an unchanged per-frame `Build()`.
    std::unordered_map<ResourceHandle, PendingCrossExecutionAcquire> m_pendingCrossExecutionAcquire;
    /// Pending cross-execution acquires for transient resources, keyed by in-flight slot: each slot owns a
    /// separate copy of every transient, so each slot has its own ownership history.
    std::vector<std::unordered_map<ResourceHandle, PendingCrossExecutionAcquire>> m_pendingTransientCrossExecution;

    std::unordered_map<std::string, RenderGraphNode> m_renderGraphNodes;
    CompiledRenderGraph m_compiledGraph;

    DependencyGraph<std::string> m_dependencyGraph;
    /// The injected services, declared **before** the members whose construction dereferences them: a
    /// member initialiser list runs in declaration order, so putting this first is what lets
    /// `RequireServices` reject a missing one by name before anything dereferences it.
    RenderGraphServices m_services;
    /// Owned fallback for callers that did not inject a service; B1b-5b lets tests/builder construction
    /// opt into heap nodes without threading a service, and the descriptor lifetime follows the graph.
    std::unique_ptr<DescriptorHeapService> m_ownedDescriptorHeap;
    ShaderAssetManager m_shaderAssetManager;
    /// The graph's default shader source, used when `m_services.shaderSource` is null. Declared here so
    /// it outlives every load the builder performs; the services struct holds only a borrowed pointer.
    FileShaderSourceProvider m_defaultShaderSource{"shaders"};
    VkDevice m_vkDevice = VK_NULL_HANDLE;
    VkDeviceSize m_minUniformBufferOffsetAlignment = 1;
    VkDeviceSize m_minStorageBufferOffsetAlignment = 1;
    /// Device descriptor-range limits, read once at construction and checked at Build() (#339).
    VkDeviceSize m_maxUniformBufferRange = 0;
    VkDeviceSize m_maxStorageBufferRange = 0;
    /// Graph-owned buffers this build binds through the heap. Their allocation gains
    /// `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`; the registry keeps the caller's declaration.
    std::unordered_set<ResourceHandle> m_heapBoundBufferHandles;
    // Owns submission, cross-queue synchronization and waiting. The graph only records.
    RenderGraphExecutor m_executor;
    uint64_t m_nextExecution = 0;                       ///< Execution counter a trace is labelled with.
    std::function<void(RenderGraphTrace)> m_traceSink;  ///< Set by SetTraceSink; empty means no trace is recorded.
    /// Set by SetTimingSink; empty means timing is off and no timestamp queries are recorded.
    std::function<void(RenderGraphTrace)> m_timingSink;
    /// Per in-flight slot timestamp query pools and their layout query counts.
    std::vector<TimingSlotState> m_timingSlots;
    /// Executions whose timing results are pending readback or delivery, in execution order.
    std::deque<PendingTiming> m_pendingTimings;
    /// One entry per in-flight slot, rebuilt only when `m_transientPlanKey` changes.
    std::vector<TransientSlotStorage> m_transientSlots;
    /// Slot whose instance `ResolveResource` and the recording paths read: the execution being recorded.
    uint32_t m_currentTransientSlot = 0;
    /// Identity of the layout `m_transientSlots` currently holds. Empty before the first successful
    /// build; a different key means the old arenas must be drained and rebuilt.
    std::string m_transientPlanKey;
    /// Host-visible root arenas, one per in-flight slot (B1b-4 / B2b). The host owns each layout.
    static constexpr VkDeviceSize kRootCapacity = 64ULL * 1024;
    std::vector<RootArena> m_rootArenas;
    uint32_t m_currentRootSlot = 0;

    /// Static slots reused across builds, keyed by descriptor content.
    std::unordered_map<DescriptorKey, DescriptorSlot, DescriptorKeyHash> m_descriptorCache;
    /// Pipelines reused across builds when no shared `PipelineCache` is injected, keyed on every input
    /// that changes the created pipeline but not on any descriptor or layout state (B2c/#17). Owned here;
    /// compiled nodes do not destroy them. With a shared cache injected this map stays empty and the
    /// cache's entries are borrowed instead.
    std::unordered_map<std::string, VkPipeline> m_pipelineCache;
    /// The last plan's numbers, so a caller can ask what aliasing bought without reaching into the build.
    /// One slot's plan: `m_transientSlots` holds `inFlightCount` copies bound at these offsets.
    TransientMemoryPlan m_transientMemoryPlan;

    ResourceDescRegistry m_resourceDescRegistry;
    /// Graph-owned persistent resources, allocated at Build() through the injected allocator. The graph
    /// owns the object; the allocator owns the memory and the concrete Vulkan class.
    std::unordered_map<ResourceHandle, std::unique_ptr<IGraphResource>> m_ownedResources;
    /// Per-node shader binding tables, allocated at Build() through the injected allocator.
    std::unordered_map<std::string, std::unique_ptr<IGraphBuffer>> m_shaderBindingTables;
    /// The group handles last written into each node's SBT, keyed like `m_shaderBindingTables`.
    ///
    /// A per-frame `Build()` with unchanged shader content must not rewrite the buffer an in-flight
    /// trace may still read (#307). When the handles do change, the write is preceded by a drain.
    std::unordered_map<std::string, std::vector<uint8_t>> m_shaderBindingTableHandles;
    std::unordered_map<ResourceHandle, IGraphResource*> m_importedResources;
    /// The kind each imported handle was first bound to, so an acceleration-structure import cannot be
    /// re-pointed to another resource kind (#400). Buffer/image re-pointing stays permitted (#83).
    std::unordered_map<ResourceHandle, ResourceKind> m_importedResourceKinds;
    /// Identity of every imported acceleration structure at its last import, so a structure recreated or
    /// mutated in place without a re-import is rejected by name (#400).
    std::unordered_map<ResourceHandle, ImportedAccelerationStructureIdentity> m_importedAccelerationStructureIdentities;
    /// Imported acceleration structures each in-flight slot used, so a later execution cannot rebuild or
    /// overwrite a structure an in-flight execution of this builder is still using (#400).
    std::vector<std::vector<AccelerationStructureExecutionUse>> m_inFlightAccelerationStructureUses;
    /// The layout each imported image is in before every execution, when the caller stated one. Seeded
    /// into the per-execution access state so the first-use barrier preserves the imported content
    /// instead of discarding it through `VK_IMAGE_LAYOUT_UNDEFINED`. Absent for `UNDEFINED`.
    std::unordered_map<ResourceHandle, VkImageLayout> m_importedImageLayouts;
};

RenderGraphBuilder::Impl::Impl(const RenderGraphServices& services, uint32_t inFlightCount)
    : m_services(RequireServices(services))
    , m_shaderAssetManager(m_services.device->GetDevice())
    , m_vkDevice(m_services.device->GetDevice())
    , m_executor(m_services.device, inFlightCount)
{
    Initialise();
}

void RenderGraphBuilder::Impl::Initialise()
{
    if (m_services.descriptorHeap == nullptr && m_services.device->IsDescriptorHeapEnabled())
    {
        m_ownedDescriptorHeap = std::make_unique<DescriptorHeapService>();
        m_ownedDescriptorHeap->Initialize(m_services.device);
        m_services.descriptorHeap = m_ownedDescriptorHeap.get();
    }
    if (m_services.pipelineCache != nullptr && m_services.pipelineCache->GetDevice() != m_vkDevice)
    {
        // A cache from another device holds handles this driver cannot use, and borrowing one would
        // surface as an invalid-handle VUID at bind time instead of at the call that mixed them.
        throw std::runtime_error(
            "RenderGraphBuilder: services.pipelineCache was created on a different VkDevice than "
            "services.device. A pipeline cache is device-scoped; create one per device.");
    }
    if (m_services.shaderCache != nullptr && m_services.shaderCache->GetDevice() != m_vkDevice)
    {
        throw std::runtime_error(
            "RenderGraphBuilder: services.shaderCache was created on a different VkDevice than "
            "services.device. A shader module belongs to the device that created it; create one cache per device.");
    }
    VkPhysicalDeviceProperties deviceProperties{};
    vkGetPhysicalDeviceProperties(m_services.device->GetPhysicalDevice(), &deviceProperties);
    m_minUniformBufferOffsetAlignment = deviceProperties.limits.minUniformBufferOffsetAlignment;
    m_minStorageBufferOffsetAlignment = deviceProperties.limits.minStorageBufferOffsetAlignment;
    m_maxUniformBufferRange = deviceProperties.limits.maxUniformBufferRange;
    m_maxStorageBufferRange = deviceProperties.limits.maxStorageBufferRange;
    m_inFlightAccelerationStructureUses.resize(m_executor.GetInFlightCount());
}

RenderGraphBuilder::Impl::~Impl()
{
    // Before destroying anything the GPU may still be using. `Execute(RenderGraphExecuteInfo)` submits
    // without waiting, so a builder destroyed right after a non-blocking Execute would free its pipelines
    // while its command buffers are still pending
    // (`VUID-vkDestroyPipeline-pipeline-00765`). The executor's own destructor waits, but it runs after
    // this body, which is too late.
    m_executor.WaitIdle();
    // Timing results are not delivered from the destructor: the sink may run arbitrary caller code, and
    // the documented contract is to call PollTimings() or WaitIdle() before destroying the builder. After
    // the GPU is idle the query pools and pending records can be released safely.
    m_pendingTimings.clear();
    m_timingSlots.clear();
    m_compiledGraph.Destroy(m_vkDevice);
    DestroyCachedPipelines();
    ReleaseCachedDescriptors();
    // The GPU is idle, so the graph-owned per-subresource attachment views can be destroyed; they name
    // images that are torn down next (transients below) or with this builder (owned resources).
    DestroyAllAttachmentViews();
    // After the compiled graph, because its descriptors and pipelines name these buffers, and before the
    // device goes away, because the blocks hold memory this class owns.
    DestroyAliasedTransients();
    for (RootArena& arena : m_rootArenas)
    {
        if (arena.mapped != nullptr) m_services.resourceAllocator->UnmapMemory(arena.allocation);
        if (arena.buffer != VK_NULL_HANDLE || !arena.allocation.IsNull())
        {
            m_services.resourceAllocator->FreeBuffer(arena.buffer, arena.allocation);
        }
    }
    m_rootArenas.clear();
    m_vkDevice = VK_NULL_HANDLE;
}

RenderGraphBuilder::RenderGraphBuilder(const RenderGraphServices& services, uint32_t inFlightCount)
    : m_impl(std::make_unique<Impl>(services, inFlightCount))
{
}

RenderGraphBuilder::~RenderGraphBuilder() = default;

const CompiledRenderGraph& RenderGraphBuilder::GetCompiledGraph() const { return m_impl->m_compiledGraph; }

void RenderGraphBuilder::WaitIdle() { m_impl->WaitIdle(); }

void RenderGraphBuilder::ReleaseCachedDeviceObjects() { m_impl->ReleaseCachedDeviceObjects(); }

RenderGraphBuilder& RenderGraphBuilder::AddResource(const ResourceHandle& handle, ResourceDesc desc)
{
    m_impl->AddResource(handle, std::move(desc));
    return *this;
}

RenderGraphBuilder& RenderGraphBuilder::ImportResource(const ResourceHandle& handle, IGraphResource* resource,
                                                       VkImageLayout currentLayout)
{
    m_impl->ImportResource(handle, resource, currentLayout);
    return *this;
}

std::optional<ResourceDesc> RenderGraphBuilder::GetResourceDesc(const ResourceHandle& handle) const
{
    return m_impl->GetResourceDesc(handle);
}

IGraphResource* RenderGraphBuilder::ResolveResource(const ResourceHandle& handle) const
{
    return m_impl->ResolveResource(handle);
}

const TransientMemoryPlan& RenderGraphBuilder::GetTransientMemoryPlan() const { return m_impl->m_transientMemoryPlan; }

void RenderGraphBuilder::AddNode(const RenderGraphNodeCreateInfo& nodeCreateInfo) { m_impl->AddNode(nodeCreateInfo); }

void RenderGraphBuilder::AddDependency(const std::string& fromNode, const std::string& toNode)
{
    m_impl->AddDependency(fromNode, toNode);
}

void RenderGraphBuilder::Build() { m_impl->Build(); }

void RenderGraphBuilder::Execute() { m_impl->Execute(); }

void RenderGraphBuilder::SetTraceSink(std::function<void(RenderGraphTrace)> sink)
{
    m_impl->m_traceSink = std::move(sink);
}

void RenderGraphBuilder::SetTimingSink(std::function<void(RenderGraphTrace)> sink)
{
    m_impl->SetTimingSink(std::move(sink));
}

std::size_t RenderGraphBuilder::PollTimings() { return m_impl->PollTimings(); }

void RenderGraphBuilder::Execute(const RenderGraphExecuteInfo& info) { m_impl->Execute(info); }

std::vector<std::string> RenderGraphBuilder::GetExecutionOrder() const { return m_impl->GetExecutionOrder(); }

const RenderGraphExecutionPlan& RenderGraphBuilder::GetExecutionPlan() const
{
    return m_impl->m_compiledGraph.GetExecutionPlan();
}

std::string RenderGraphBuilder::ToMermaid() const { return m_impl->ToMermaid(); }

std::string RenderGraphBuilder::ToDot() const { return m_impl->ToDot(); }

namespace
{
/// Append a scalar field to a pipeline-cache key. The key is a byte string rather than a hash so two
/// different declarations cannot collide into the wrong pipeline.
template <typename T>
void AppendPipelineKey(std::string& key, const T& value)
{
    static_assert(std::is_trivially_copyable_v<T>);
    key.append(reinterpret_cast<const char*>(&value), sizeof(T));
}

}  // namespace

std::string MakePipelineKey(QueueType queueType, const std::vector<std::uint64_t>& shaderHashes,
                            std::span<const VkShaderStageFlagBits> shaderStages, const PSODesc& pso,
                            const std::vector<VkFormat>& colorFormats, VkFormat depthFormat,
                            const std::vector<SpecializationValue>& specializationConstants)
{
    std::string key;
    AppendPipelineKey(key, static_cast<uint32_t>(queueType));
    // The stage layout is part of the pipeline: the same shader hash bound to a different stage, or a
    // vertex pipeline and a mesh pipeline with the same content, must not share a cache entry.
    AppendPipelineKey(key, static_cast<uint32_t>(shaderStages.size()));
    for (const VkShaderStageFlagBits stage : shaderStages) AppendPipelineKey(key, static_cast<uint32_t>(stage));
    AppendPipelineKey(key, static_cast<uint32_t>(shaderHashes.size()));
    for (const std::uint64_t hash : shaderHashes) AppendPipelineKey(key, hash);

    // A mesh pipeline has no vertex input stage, so its vertex-input, input-assembly and vertexType fields
    // are neither applied nor keyed; keeping them in the key would make two declarations that create the
    // same pipeline miss each other. A vertex pipeline keys every vertex-input declaration field, including
    // the caller-supplied bindings and attributes and the explicit no-vertex-input mode.
    if (!IsMeshPipeline(shaderStages))
    {
        AppendPipelineKey(key, static_cast<uint32_t>(pso.vertexInputMode));
        AppendPipelineKey(key, static_cast<uint32_t>(pso.vertexType));
        AppendPipelineKey(key, static_cast<uint32_t>(pso.vertexInput.bindings.size()));
        for (const VkVertexInputBindingDescription& binding : pso.vertexInput.bindings)
        {
            AppendPipelineKey(key, binding.binding);
            AppendPipelineKey(key, binding.stride);
            AppendPipelineKey(key, static_cast<uint32_t>(binding.inputRate));
        }
        AppendPipelineKey(key, static_cast<uint32_t>(pso.vertexInput.attributes.size()));
        for (const VkVertexInputAttributeDescription& attribute : pso.vertexInput.attributes)
        {
            AppendPipelineKey(key, attribute.location);
            AppendPipelineKey(key, attribute.binding);
            AppendPipelineKey(key, static_cast<uint32_t>(attribute.format));
            AppendPipelineKey(key, attribute.offset);
        }
        AppendPipelineKey(key, static_cast<uint32_t>(pso.inputAssembly.topology));
        AppendPipelineKey(key, static_cast<uint8_t>(pso.inputAssembly.primitiveRestart));
    }
    // The effective dynamic-state list, canonicalised so declaration order does not matter: the declared
    // entries plus the M13a flags, deduplicated and sorted by enum value. The declared values of each dynamic
    // field (depth bias, blend constants, vertex input) are keyed below/above as well.
    std::vector<uint32_t> dynamicStates;
    dynamicStates.reserve(pso.dynamicStates.size() + 2);
    for (const DynamicState dynamicState : pso.dynamicStates)
    {
        dynamicStates.push_back(static_cast<uint32_t>(dynamicState));
    }
    if (pso.rasterState.dynamicDepthBias) dynamicStates.push_back(static_cast<uint32_t>(DynamicState::DEPTH_BIAS));
    if (pso.blendState.dynamicBlendConstants)
    {
        dynamicStates.push_back(static_cast<uint32_t>(DynamicState::BLEND_CONSTANTS));
    }
    std::sort(dynamicStates.begin(), dynamicStates.end());
    dynamicStates.erase(std::unique(dynamicStates.begin(), dynamicStates.end()), dynamicStates.end());
    AppendPipelineKey(key, static_cast<uint32_t>(dynamicStates.size()));
    for (const uint32_t dynamicState : dynamicStates) AppendPipelineKey(key, dynamicState);
    AppendPipelineKey(key, static_cast<uint32_t>(pso.rasterState.fillMode));
    AppendPipelineKey(key, static_cast<uint32_t>(pso.rasterState.cullMode));
    AppendPipelineKey(key, static_cast<uint32_t>(pso.rasterState.frontFace));
    AppendPipelineKey(key, static_cast<uint8_t>(pso.rasterState.depthClamp));
    AppendPipelineKey(key, static_cast<uint8_t>(pso.rasterState.depthBias));
    AppendPipelineKey(key, pso.rasterState.depthBiasConstant);
    AppendPipelineKey(key, pso.rasterState.depthBiasClamp);
    AppendPipelineKey(key, pso.rasterState.depthBiasSlope);
    AppendPipelineKey(key, static_cast<uint8_t>(pso.depthStencilState.depthTestEnable));
    AppendPipelineKey(key, static_cast<uint8_t>(pso.depthStencilState.depthWriteEnable));
    AppendPipelineKey(key, static_cast<uint32_t>(pso.depthStencilState.depthCompare));
    AppendPipelineKey(key, static_cast<uint8_t>(pso.depthStencilState.depthBoundsTestEnable));
    AppendPipelineKey(key, pso.depthStencilState.depthBoundsMinValue);
    AppendPipelineKey(key, pso.depthStencilState.depthBoundsMaxValue);
    AppendPipelineKey(key, static_cast<uint8_t>(pso.depthStencilState.stencilEnable));
    if (pso.depthStencilState.stencilEnable)
    {
        for (const StencilOpState* pStencil : {&pso.depthStencilState.front, &pso.depthStencilState.back})
        {
            AppendPipelineKey(key, pStencil->failOp);
            AppendPipelineKey(key, pStencil->passOp);
            AppendPipelineKey(key, pStencil->depthFailOp);
            AppendPipelineKey(key, static_cast<uint32_t>(pStencil->compareOp));
            AppendPipelineKey(key, pStencil->compareMask);
            AppendPipelineKey(key, pStencil->writeMask);
            AppendPipelineKey(key, pStencil->reference);
        }
    }
    AppendPipelineKey(key, pso.blendState.attachmentCount);
    for (uint32_t i = 0; i < pso.blendState.attachmentCount && i < MAX_COLOR_ATTACHMENTS; ++i)
    {
        const ColorBlendAttachment& attachment = pso.blendState.attachments[i];
        AppendPipelineKey(key, static_cast<uint8_t>(attachment.blendEnable));
        AppendPipelineKey(key, static_cast<uint32_t>(attachment.srcColor));
        AppendPipelineKey(key, static_cast<uint32_t>(attachment.dstColor));
        AppendPipelineKey(key, static_cast<uint32_t>(attachment.colorOp));
        AppendPipelineKey(key, static_cast<uint32_t>(attachment.srcAlpha));
        AppendPipelineKey(key, static_cast<uint32_t>(attachment.dstAlpha));
        AppendPipelineKey(key, static_cast<uint32_t>(attachment.alphaOp));
        AppendPipelineKey(key, attachment.colorWriteMask);
    }
    AppendPipelineKey(key, static_cast<uint8_t>(pso.blendState.independentBlendEnable));
    for (const float blendConstant : pso.blendState.blendConstants) AppendPipelineKey(key, blendConstant);
    AppendPipelineKey(key, static_cast<uint8_t>(pso.blendState.logicOpEnable));
    AppendPipelineKey(key, static_cast<uint32_t>(pso.blendState.logicOp));
    AppendPipelineKey(key, pso.multisampleState.sampleCount);
    // The sample mask decides which samples of a pixel are covered; two declarations differing only in
    // the mask must not share a cache entry.
    AppendPipelineKey(key, static_cast<uint32_t>(pso.multisampleState.sampleMask.size()));
    for (const uint32_t maskWord : pso.multisampleState.sampleMask) AppendPipelineKey(key, maskWord);
    AppendPipelineKey(key, static_cast<uint8_t>(pso.multisampleState.sampleShadingEnable));
    AppendPipelineKey(key, pso.multisampleState.minSampleShading);
    AppendPipelineKey(key, static_cast<uint8_t>(pso.multisampleState.alphaToCoverageEnable));
    AppendPipelineKey(key, static_cast<uint8_t>(pso.multisampleState.sampleLocations.sampleLocationsEnable));
    AppendPipelineKey(key, pso.multisampleState.sampleLocations.sampleLocationsPerPixel);
    AppendPipelineKey(key, pso.multisampleState.sampleLocations.sampleLocationGridWidth);
    AppendPipelineKey(key, pso.multisampleState.sampleLocations.sampleLocationGridHeight);
    for (const SampleLocation& location : pso.multisampleState.sampleLocations.sampleLocations)
    {
        AppendPipelineKey(key, location.x);
        AppendPipelineKey(key, location.y);
    }

    AppendPipelineKey(key, static_cast<uint32_t>(colorFormats.size()));
    for (const VkFormat format : colorFormats) AppendPipelineKey(key, static_cast<uint32_t>(format));
    AppendPipelineKey(key, static_cast<uint32_t>(depthFormat));

    AppendPipelineKey(key, static_cast<uint32_t>(specializationConstants.size()));
    for (const SpecializationValue& constant : specializationConstants)
    {
        AppendPipelineKey(key, constant.id);
        AppendPipelineKey(key, constant.value);
    }
    return key;
}

bool RenderGraphBuilder::Impl::DescriptorKey::operator==(const DescriptorKey& other) const
{
    if (type != other.type || layout != other.layout || address != other.address || size != other.size)
    {
        return false;
    }
    const bool bImage = type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (!bImage) return true;
    return view.flags == other.view.flags && view.image == other.view.image && view.viewType == other.view.viewType &&
           view.format == other.view.format && view.components.r == other.view.components.r &&
           view.components.g == other.view.components.g && view.components.b == other.view.components.b &&
           view.components.a == other.view.components.a &&
           view.subresourceRange.aspectMask == other.view.subresourceRange.aspectMask &&
           view.subresourceRange.baseMipLevel == other.view.subresourceRange.baseMipLevel &&
           view.subresourceRange.levelCount == other.view.subresourceRange.levelCount &&
           view.subresourceRange.baseArrayLayer == other.view.subresourceRange.baseArrayLayer &&
           view.subresourceRange.layerCount == other.view.subresourceRange.layerCount;
}

std::size_t RenderGraphBuilder::Impl::DescriptorKeyHash::operator()(const DescriptorKey& key) const
{
    std::size_t seed = std::hash<uint32_t>{}(static_cast<uint32_t>(key.type));
    seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(static_cast<uint32_t>(key.layout)));
    seed = CombineDescriptorHash(seed, std::hash<uint64_t>{}(key.address));
    seed = CombineDescriptorHash(seed, std::hash<uint64_t>{}(key.size));
    const bool bImage = key.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || key.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    if (bImage)
    {
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.flags));
        seed = CombineDescriptorHash(seed, std::hash<uint64_t>{}(reinterpret_cast<uint64_t>(key.view.image)));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(static_cast<uint32_t>(key.view.viewType)));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(static_cast<uint32_t>(key.view.format)));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.subresourceRange.aspectMask));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.subresourceRange.baseMipLevel));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.subresourceRange.levelCount));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.subresourceRange.baseArrayLayer));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.subresourceRange.layerCount));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.components.r));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.components.g));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.components.b));
        seed = CombineDescriptorHash(seed, std::hash<uint32_t>{}(key.view.components.a));
    }
    return seed;
}

void RenderGraphBuilder::Impl::WaitIdle()
{
    m_executor.WaitIdle();
    PollTimings();
}

void RenderGraphBuilder::Impl::SetTimingSink(std::function<void(RenderGraphTrace)> sink)
{
    m_timingSink = std::move(sink);
}

void RenderGraphBuilder::Impl::ReleaseCachedDeviceObjects()
{
    DestroyCachedPipelines();
    ReleaseCachedDescriptors();
    // The caller promises the GPU is idle; dropping the per-subresource attachment views keeps a swapchain
    // or image re-point from holding stale view handles. The next Build/Execute recreates them on demand.
    DestroyAllAttachmentViews();
}

void RenderGraphBuilder::Impl::DestroyCachedPipelines()
{
    // Only the fallback map. A shared cache's entries belong to a caller-owned object that may serve
    // another builder or graph, so this builder must never destroy them.
    for (const auto& entry : m_pipelineCache)
    {
        if (entry.second != VK_NULL_HANDLE) vkDestroyPipeline(m_vkDevice, entry.second, nullptr);
    }
    m_pipelineCache.clear();
}

void RenderGraphBuilder::Impl::ReleaseCachedDescriptors()
{
    if (m_services.descriptorHeap != nullptr)
    {
        for (const auto& entry : m_descriptorCache)
        {
            m_services.descriptorHeap->Release(entry.second);
        }
    }
    m_descriptorCache.clear();
}

void RenderGraphBuilder::Impl::EnsureRootArena(uint32_t slot)
{
    if (m_rootArenas.size() <= slot) m_rootArenas.resize(slot + 1);
    RootArena& arena = m_rootArenas[slot];
    if (arena.buffer != VK_NULL_HANDLE) return;
    m_services.resourceAllocator->AllocateBuffer(
        kRootCapacity, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        GraphMemoryUsage::CpuToGpu, arena.buffer, arena.allocation);
    arena.mapped = static_cast<std::byte*>(m_services.resourceAllocator->MapMemory(arena.allocation));
    arena.address = m_services.device->GetBufferDeviceAddress(arena.buffer);
}

RenderGraphRootSlice RenderGraphBuilder::Impl::AllocateRoot(size_t size, size_t alignment)
{
    if (size == 0 || alignment == 0) throw std::runtime_error("RenderGraphBuilder: invalid root allocation");
    EnsureRootArena(m_currentRootSlot);
    RootArena& arena = m_rootArenas[m_currentRootSlot];
    const VkDeviceSize aligned = (arena.cursor + alignment - 1) / alignment * alignment;
    if (aligned + size > kRootCapacity)
    {
        throw std::runtime_error("RenderGraphBuilder: root arena exhausted");
    }
    RenderGraphRootSlice slice{};
    slice.host = arena.mapped + aligned;
    slice.deviceAddress = arena.address + aligned;
    slice.size = size;
    arena.cursor = aligned + size;
    return slice;
}

void RenderGraphBuilder::Impl::AddResource(const ResourceHandle& handle, ResourceDesc desc)
{
    const ResourceLifetime lifetime = std::visit([](const auto& d) { return d.lifetime; }, desc);
    if (lifetime == ResourceLifetime::Imported)
    {
        // AddResource means "the graph allocates this", so a desc asking to be Imported contradicts the
        // call. Reported here rather than at Build because it is a mistake at the line that made it.
        throw std::runtime_error("AddResource('" + handle +
                                 "') declares lifetime Imported, but AddResource is the call that makes the "
                                 "graph allocate a resource. Use ImportResource for one the graph does not own.");
    }
    ValidateResourceDesc(handle, desc);
    m_resourceDescRegistry[handle] = std::move(desc);
}

void RenderGraphBuilder::Impl::ImportResource(const ResourceHandle& handle, IGraphResource* resource,
                                              VkImageLayout currentLayout)
{
    if (resource == nullptr)
    {
        throw std::runtime_error("ImportResource('" + handle +
                                 "'): the resource is null; the graph keeps the pointer and resolves every use "
                                 "through it, so it must name a live resource object.");
    }
    if (currentLayout != VK_IMAGE_LAYOUT_UNDEFINED && resource->GetResourceKind() != ResourceKind::IMAGE)
    {
        throw std::runtime_error("ImportResource('" + handle +
                                 "') states a current layout, but the imported "
                                 "resource is not an image. Layouts only describe images.");
    }
    const ResourceKind kind = resource->GetResourceKind();
    const auto previousKind = m_importedResourceKinds.find(handle);
    if (previousKind != m_importedResourceKinds.end() && previousKind->second != kind &&
        (previousKind->second == ResourceKind::ACCELERATION_STRUCTURE || kind == ResourceKind::ACCELERATION_STRUCTURE))
    {
        const auto kindPhrase = [](ResourceKind value)
        {
            switch (value)
            {
                case ResourceKind::BUFFER:
                    return "a buffer";
                case ResourceKind::IMAGE:
                    return "an image";
                case ResourceKind::ACCELERATION_STRUCTURE:
                    return "an acceleration structure";
                case ResourceKind::SAMPLER:
                    return "a sampler";
            }
            return "a resource";
        };
        throw std::runtime_error("ImportResource('" + handle + "'): the handle was imported as " +
                                 kindPhrase(previousKind->second) + " and cannot be re-pointed to " + kindPhrase(kind) +
                                 "; an acceleration-structure import must stay kind ACCELERATION_STRUCTURE so "
                                 "the graph's AS uses, barriers and in-flight tracking keep addressing the same "
                                 "structure. Import a different resource under a different handle.");
    }
    if (kind == ResourceKind::ACCELERATION_STRUCTURE)
    {
        // Validate at the import line as well as at Build/Execute: an acceleration structure is host-owned,
        // and a half-initialised one is already a contract violation before any node names it (#400 M6).
        const auto* pAccelerationStructure = static_cast<const IGraphAccelerationStructure*>(resource);
        ValidateAccelerationStructureContract(
            "ImportResource('" + handle + "') imported an invalid acceleration structure: ", *pAccelerationStructure);
        ImportedAccelerationStructureIdentity identity;
        identity.handle = pAccelerationStructure->GetAccelerationStructure();
        identity.address = pAccelerationStructure->GetDeviceAddress();
        identity.backingBuffer = pAccelerationStructure->GetBackingBuffer();
        identity.backingUsage = pAccelerationStructure->GetBackingBufferUsage();
        m_importedAccelerationStructureIdentities[handle] = identity;
    }
    m_importedResources[handle] = resource;
    m_importedResourceKinds[handle] = kind;
    // Re-importing resets the statement: the default clears a layout a previous import set, which is what
    // a caller re-pointing at a fresh resource means.
    if (currentLayout == VK_IMAGE_LAYOUT_UNDEFINED)
    {
        m_importedImageLayouts.erase(handle);
    }
    else
    {
        m_importedImageLayouts[handle] = currentLayout;
    }
}

std::optional<ResourceDesc> RenderGraphBuilder::Impl::GetResourceDesc(const ResourceHandle& handle) const
{
    auto it = m_resourceDescRegistry.find(handle);
    return it != m_resourceDescRegistry.end() ? std::optional<ResourceDesc>{it->second} : std::nullopt;
}

IGraphResource* RenderGraphBuilder::Impl::ResolveResource(const ResourceHandle& handle) const
{
    return ResolveResourceForSlot(m_currentTransientSlot, handle);
}

namespace
{
/// @param desc A resource declaration.
/// @return True when the declaration asks the graph to give it storage inside an aliasing block (a
///         `Transient`), instead of letting the resource manager allocate one of its own.
bool IsAliasedTransient(const ResourceDesc& desc);
}  // namespace

IGraphResource* RenderGraphBuilder::Impl::ResolveResourceForSlot(uint32_t slot, const ResourceHandle& handle) const
{
    if (auto it = m_importedResources.find(handle); it != m_importedResources.end())
    {
        return it->second;
    }
    // Before the persistent map: an aliased buffer is not among the persistent resources at all, and
    // looking there first would find a same-named resource from an earlier build if one ever existed.
    // The slot is the execution's own copy; a handle with no instance in this slot falls through like
    // any other.
    if (slot < m_transientSlots.size())
    {
        const TransientSlotStorage& storage = m_transientSlots[slot];
        if (auto it = storage.buffers.find(handle); it != storage.buffers.end())
        {
            return it->second.get();
        }
        if (auto it = storage.images.find(handle); it != storage.images.end())
        {
            return it->second.get();
        }
    }
    if (auto it = m_ownedResources.find(handle); it != m_ownedResources.end())
    {
        return it->second.get();
    }
    return nullptr;
}

bool RenderGraphBuilder::Impl::IsPerExecutionResource(const ResourceHandle& handle) const
{
    if (m_importedResources.find(handle) != m_importedResources.end()) return true;
    const auto desc = m_resourceDescRegistry.find(handle);
    return desc != m_resourceDescRegistry.end() && IsAliasedTransient(desc->second);
}

bool RenderGraphBuilder::Impl::IsImportedResource(const ResourceHandle& handle) const
{
    return m_importedResources.find(handle) != m_importedResources.end();
}

bool RenderGraphBuilder::Impl::NodeUsesHeap(const RenderGraphNode& node)
{
    // CompileRenderGraphNode only loads a reflection, creates a pipeline and binds descriptors when at
    // least one valid shader key resolves. A node with no shader is a no-op and binds nothing.
    for (const ShaderAssetKey& key : node.shaders)
    {
        if (key.IsValid()) return true;
    }
    for (const ShaderAssetKey& key : node.rtShaders)
    {
        if (key.IsValid()) return true;
    }
    return false;
}

const char* RenderGraphBuilder::Impl::HeapRegionName(HeapRegion region)
{
    switch (region)
    {
        case HeapRegion::Image:
            return "image";
        case HeapRegion::Buffer:
            return "buffer";
        case HeapRegion::Count:
            break;
    }
    return "unknown";
}

const char* RenderGraphBuilder::Impl::HeapRegionStaticCapacityField(HeapRegion region)
{
    switch (region)
    {
        case HeapRegion::Image:
            return "imageSlots";
        case HeapRegion::Buffer:
            return "bufferSlots";
        case HeapRegion::Count:
            break;
    }
    return "slots";
}

uint32_t RenderGraphBuilder::Impl::HeapRegionStaticCapacity(const DescriptorHeapService::Config& config,
                                                            HeapRegion region)
{
    switch (region)
    {
        case HeapRegion::Image:
            return config.imageSlots;
        case HeapRegion::Buffer:
            return config.bufferSlots;
        case HeapRegion::Count:
            break;
    }
    return 0;
}

std::optional<RenderGraphBuilder::Impl::HeapRegion> RenderGraphBuilder::Impl::HeapRegionOfDescriptorType(
    VkDescriptorType type)
{
    switch (type)
    {
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            return HeapRegion::Image;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            return HeapRegion::Buffer;
        default:
            return std::nullopt;
    }
}

std::optional<RenderGraphBuilder::Impl::HeapRegion> RenderGraphBuilder::Impl::HeapRegionForUse(
    const ResolvedResourceUse& use, ResourceKind kind)
{
    switch (use.usage)
    {
        case ResourceUsage::SAMPLED:
        case ResourceUsage::STORAGE_IMAGE:
            if (kind == ResourceKind::IMAGE) return HeapRegion::Image;
            return std::nullopt;
        case ResourceUsage::STORAGE_BUFFER:
        case ResourceUsage::UNIFORM_BUFFER:
        case ResourceUsage::DRAW_COMMAND_BUFFER:
            if (kind == ResourceKind::BUFFER) return HeapRegion::Buffer;
            return std::nullopt;
        case ResourceUsage::ACCEL_STRUCTURE:
            // M5 (#399): an acceleration structure reaches a shader as a device address in root data,
            // converted with OpConvertUToAccelerationStructureKHR. It is never bound through a
            // descriptor-heap slot, so the graph acquires neither a static nor a ring AS descriptor.
            return std::nullopt;
        default:
            return std::nullopt;
    }
}

std::optional<RenderGraphBuilder::Impl::HeapDescriptorSpec> RenderGraphBuilder::Impl::DescribeHeapDescriptor(
    const ResolvedResourceUse& use, const IGraphResource* pResource) const
{
    if (pResource == nullptr) return std::nullopt;
    const std::optional<HeapRegion> region = HeapRegionForUse(use, pResource->GetResourceKind());
    if (!region.has_value()) return std::nullopt;

    HeapDescriptorSpec spec;
    spec.region = *region;
    switch (*region)
    {
        case HeapRegion::Image:
        {
            const auto* pImage = static_cast<const IGraphImage*>(pResource);
            spec.type = use.usage == ResourceUsage::SAMPLED ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                            : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            spec.key.type = spec.type;
            spec.key.layout = use.usage == ResourceUsage::SAMPLED ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                                                  : VK_IMAGE_LAYOUT_GENERAL;
            // The descriptor-heap image descriptor is written from a view create info, so the per-use view
            // is a narrowed create info: whole-image for an absent/whole range, otherwise a 2D or 2D-array
            // view over the declared mip/layer rectangle. The key compares the view fields the descriptor
            // write depends on, including image, type and subresource range, so two ranges of one image
            // never share a descriptor (#404, M12b).
            spec.key.view = ResolveImageUseViewCreateInfo(use, *pImage);
            break;
        }
        case HeapRegion::Buffer:
        {
            const auto* pBuffer = static_cast<const IGraphBuffer*>(pResource);
            VkDeviceSize offset = 0;
            VkDeviceSize size = pBuffer->GetSize();
            if (use.bufferRange.has_value())
            {
                offset = use.bufferRange->offset;
                size = use.bufferRange->size;
            }
            spec.type = use.usage == ResourceUsage::UNIFORM_BUFFER ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                                   : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            spec.key.type = spec.type;
            spec.key.address = m_services.device->GetBufferDeviceAddress(pBuffer->buffer()) + offset;
            spec.key.size = size;
            break;
        }
        case HeapRegion::Count:
            return std::nullopt;
    }
    return spec;
}

DescriptorSlot RenderGraphBuilder::Impl::AcquireHeapDescriptor(const HeapDescriptorSpec& spec, bool bRing) const
{
    switch (spec.type)
    {
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            return m_services.descriptorHeap->AcquireImage(spec.key.view, spec.key.layout, spec.type, bRing);
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            return m_services.descriptorHeap->AcquireBuffer(spec.key.address, spec.key.size, spec.type, bRing);
        case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:
            // Unreachable through the graph after M5 (#399): acceleration structures are root data, not
            // heap descriptors. Kept as a named error so a future caller that reintroduces an AS spec
            // fails loudly instead of acquiring a slot no root-data shader reads.
            throw std::runtime_error(
                "RenderGraphBuilder: acceleration structures are bound through root data, not a "
                "descriptor-heap slot (M5, #399); call RenderGraphNodeContext::GetAccelerationStructureAddress.");
        default:
            throw std::runtime_error("RenderGraphBuilder: unsupported heap descriptor type");
    }
}

std::pair<VkDeviceSize, VkDeviceSize> RenderGraphBuilder::Impl::ValidateHeapBufferUse(
    const std::string& nodeName, const ResourceHandle& handle, const ResolvedResourceUse& use, uint64_t bufferSize,
    VkBufferUsageFlags bufferUsage, bool bRequireAddressBit) const
{
    const bool bUniform = use.usage == ResourceUsage::UNIFORM_BUFFER;
    if (bRequireAddressBit && (bufferUsage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) == 0)
    {
        throw std::runtime_error("Node '" + nodeName + "' binds buffer '" + handle +
                                 "' to the descriptor heap, but it was created without "
                                 "VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT. The graph cannot change an imported "
                                 "buffer's usage; add the bit where the buffer is created (#337).");
    }

    VkDeviceSize offset = 0;
    VkDeviceSize size = bufferSize;
    if (use.bufferRange.has_value())
    {
        const uint64_t nAlignment = bUniform ? m_minUniformBufferOffsetAlignment : m_minStorageBufferOffsetAlignment;
        // The range is a binding claim: validate it against the buffer and this device's offset alignment
        // at Build, as the descriptor-set path's ResolveBufferRange used to, rather than handing a bad
        // range to the heap write.
        ValidateBufferRange(nodeName, handle, *use.bufferRange, bufferSize, nAlignment);
        offset = use.bufferRange->offset;
        size = use.bufferRange->size;
    }

    const VkDeviceSize nLimit = bUniform ? m_maxUniformBufferRange : m_maxStorageBufferRange;
    if (size > nLimit)
    {
        throw std::runtime_error(
            "Node '" + nodeName + "' binds buffer '" + handle + "' to the descriptor heap with a range of " +
            std::to_string(size) + " bytes, which exceeds this device's " +
            (bUniform ? "maxUniformBufferRange" : "maxStorageBufferRange") + " of " + std::to_string(nLimit) +
            " bytes; the graph neither clamps nor splits a descriptor range (#339).");
    }
    return {offset, size};
}

void RenderGraphBuilder::Impl::ValidateHeapBufferRequirements(const std::vector<std::string>& executionOrder)
{
    m_heapBoundBufferHandles.clear();
    if (m_services.descriptorHeap == nullptr) return;
    for (const std::string& nodeName : executionOrder)
    {
        const RenderGraphNode& node = m_renderGraphNodes.at(nodeName);
        if (!NodeUsesHeap(node)) continue;
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            if (!IsHeapBufferUsage(use.usage)) continue;
            if (IsImportedResource(use.handle))
            {
                const IGraphResource* pResource = m_importedResources.at(use.handle);
                if (pResource == nullptr || pResource->GetResourceKind() != ResourceKind::BUFFER) continue;
                const auto* pBuffer = static_cast<const IGraphBuffer*>(pResource);
                ValidateHeapBufferUse(nodeName, use.handle, use, pBuffer->GetSize(), pBuffer->GetBufferUsage(), true);
                continue;
            }
            const auto descIt = m_resourceDescRegistry.find(use.handle);
            if (descIt == m_resourceDescRegistry.end()) continue;
            const auto* pBufferDesc = std::get_if<BufferResourceDesc>(&descIt->second);
            if (pBufferDesc == nullptr) continue;
            const uint64_t nDeclaredSize = pBufferDesc->count * pBufferDesc->stride;
            ValidateHeapBufferUse(nodeName, use.handle, use, nDeclaredSize, pBufferDesc->usage, false);
            m_heapBoundBufferHandles.insert(use.handle);
        }
    }
}

void RenderGraphBuilder::Impl::ValidateHeapRingCapacity(const std::vector<std::string>& executionOrder) const
{
    if (m_services.descriptorHeap == nullptr) return;
    std::array<uint32_t, static_cast<size_t>(HeapRegion::Count)> counts{};
    for (const std::string& nodeName : executionOrder)
    {
        const RenderGraphNode& node = m_renderGraphNodes.at(nodeName);
        // Mirror Execute: only a node that compiles a pipeline acquires per-execution ring descriptors.
        if (node.queueType == QueueType::CPU || node.queueType == QueueType::COPY || !NodeUsesHeap(node)) continue;
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            if (!IsPerExecutionResource(use.handle)) continue;
            // Execute classifies a use by the kind of the resource it resolves (DescribeHeapDescriptor ->
            // HeapRegionForUse), not by the declaration. A transient's kind is its declaration, but an
            // imported handle may have been re-pointed since AddNode; resolving it here keeps the ledger
            // from counting a slot Execute will skip (or vice versa) and falsely reporting ring capacity.
            ResourceKind resolvedKind = use.kind;
            if (IsImportedResource(use.handle))
            {
                const IGraphResource* pResource = ResolveResource(use.handle);
                if (pResource == nullptr) continue;
                resolvedKind = pResource->GetResourceKind();
            }
            const std::optional<HeapRegion> region = HeapRegionForUse(use, resolvedKind);
            if (!region.has_value()) continue;
            ++counts[static_cast<size_t>(*region)];
        }
    }

    const DescriptorHeapService::Config& config = m_services.descriptorHeap->GetConfig();
    for (size_t i = 0; i < counts.size(); ++i)
    {
        if (counts[i] <= config.ringSlots) continue;
        const auto region = static_cast<HeapRegion>(i);
        throw std::runtime_error("RenderGraphBuilder: this graph needs " + std::to_string(counts[i]) +
                                 " ring descriptor slot(s) per execution in the " + HeapRegionName(region) +
                                 " region, but DescriptorHeapService::Config::ringSlots is " +
                                 std::to_string(config.ringSlots) + ". Raise Config::ringSlots to at least " +
                                 std::to_string(counts[i]) +
                                 "; the ring is consumed per use, not deduplicated (#340).");
    }
}

void RenderGraphBuilder::Impl::ValidateHeapStaticCapacity(const std::vector<std::string>& executionOrder) const
{
    if (m_services.descriptorHeap == nullptr) return;
    std::array<uint32_t, static_cast<size_t>(HeapRegion::Count)> nExisting{};
    for (const auto& entry : m_descriptorCache)
    {
        const std::optional<HeapRegion> region = HeapRegionOfDescriptorType(entry.first.type);
        if (region.has_value()) ++nExisting[static_cast<size_t>(*region)];
    }

    std::array<std::unordered_set<DescriptorKey, DescriptorKeyHash>, static_cast<size_t>(HeapRegion::Count)> newKeys;
    for (const std::string& nodeName : executionOrder)
    {
        const RenderGraphNode& node = m_renderGraphNodes.at(nodeName);
        if (!NodeUsesHeap(node)) continue;
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            if (IsPerExecutionResource(use.handle)) continue;
            const IGraphResource* pResource = ResolveResource(use.handle);
            const std::optional<HeapDescriptorSpec> spec = DescribeHeapDescriptor(use, pResource);
            if (!spec.has_value()) continue;
            if (m_descriptorCache.find(spec->key) != m_descriptorCache.end()) continue;
            newKeys[static_cast<size_t>(spec->region)].insert(spec->key);
        }
    }

    const DescriptorHeapService::Config& config = m_services.descriptorHeap->GetConfig();
    for (size_t i = 0; i < nExisting.size(); ++i)
    {
        const auto region = static_cast<HeapRegion>(i);
        const uint32_t nNew = static_cast<uint32_t>(newKeys[i].size());
        const uint32_t nNeeded = nExisting[i] + nNew;
        const uint32_t nCapacity = HeapRegionStaticCapacity(config, region);
        if (nNeeded <= nCapacity) continue;
        throw std::runtime_error(
            "RenderGraphBuilder: this graph needs " + std::to_string(nNeeded) + " static " + HeapRegionName(region) +
            " descriptor slot(s) (" + std::to_string(nExisting[i]) + " cached + " + std::to_string(nNew) +
            " new), but DescriptorHeapService::Config::" + HeapRegionStaticCapacityField(region) + " is " +
            std::to_string(nCapacity) + ". Raise Config::" + HeapRegionStaticCapacityField(region) + " to at least " +
            std::to_string(nNeeded) + " (#340).");
    }
}

namespace
{
/// @param desc A resource declaration.
/// @return True when the declaration asks the graph to give it storage inside an aliasing block (a
///         `Transient`), instead of letting the resource manager allocate one of its own.
bool IsAliasedTransient(const ResourceDesc& desc)
{
    return std::visit([](const auto& d) { return d.lifetime == ResourceLifetime::Transient; }, desc);
}

/// Destroys a half-compiled node's GPU objects if its compilation leaves by exception.
///
/// A guard rather than a destroy call beside each `throw`, because the failure path is the one nobody
/// exercises while writing a new declaration check: a check added here later is covered by construction,
/// whereas a check added beside a bare `throw` is covered only if its author remembers to add one. This is
/// #55's exception-safety half, and it is what lets a rejected declaration reach the caller as its own
/// message instead of as a leaked-object VUID raised inside `vkDestroyDevice` - which the debug callback
/// turns into an abort, so the message naming the node and resource is the one thing that never appears.
class HalfCompiledNodeGuard
{
public:
    HalfCompiledNodeGuard(CompiledRenderGraphNode& node, VkDevice device) : m_node(node), m_device(device) {}
    ~HalfCompiledNodeGuard()
    {
        if (!m_committed) m_node.Destroy(m_device);
    }

    /// Hand the node to the caller: it is no longer destroyed when this scope exits.
    void Commit() { m_committed = true; }

    HalfCompiledNodeGuard(const HalfCompiledNodeGuard&) = delete;
    HalfCompiledNodeGuard& operator=(const HalfCompiledNodeGuard&) = delete;

private:
    CompiledRenderGraphNode& m_node;
    VkDevice m_device;
    bool m_committed = false;
};
}  // namespace

std::optional<ShaderAssetKey> RenderGraphBuilder::Impl::LoadShaderAsset(const std::string& shaderName,
                                                                        const ShaderReflectionValidator& validator)
{
    const IShaderSourceProvider& source = ShaderSource();
    if (m_services.shaderCache != nullptr) return m_services.shaderCache->LoadShader(shaderName, source, validator);
    return m_shaderAssetManager.LoadShader(shaderName, source, validator);
}

const IShaderSourceProvider& RenderGraphBuilder::Impl::ShaderSource() const
{
    return m_services.shaderSource != nullptr ? *m_services.shaderSource : m_defaultShaderSource;
}

const ShaderAsset* RenderGraphBuilder::Impl::ResolveShaderAsset(const ShaderAssetKey& key) const
{
    if (m_services.shaderCache != nullptr) return m_services.shaderCache->GetShaderAsset(key);
    return m_shaderAssetManager.GetShaderAsset(key);
}

CompiledRenderGraphNode RenderGraphBuilder::Impl::CompileRenderGraphNode(const RenderGraphNode& rgn)
{
    // Compile the pipeline and its descriptor-heap slots from the node
    CompiledRenderGraphNode result;
    // From here on the node is owed to this scope: if any declaration check below rejects it, the objects
    // already created for it are destroyed before the exception leaves.
    HalfCompiledNodeGuard releaseOnThrow(result, m_vkDevice);
    // Copy the node's metadata: the compiled node carries everything needed at record time, so it
    // does not point back at the authoring structures.
    result.name = rgn.name;
    result.resourceUses = rgn.resourceUses;
    // Acceleration structures are imported and bound through root data, so an absent, null, zero-address
    // or misaligned structure is a named Build error before any shader or barrier can use it (#399).
    ValidateNodeAccelerationStructures(rgn.name, result.resourceUses);
    result.attachmentClearValues = rgn.attachmentClearValues;
    result.depthStencilClearValue = rgn.depthStencilClearValue;
    result.resolveAttachments = rgn.resolveAttachments;
    result.attachmentSampleCount =
        CommonAttachmentSampleCount(rgn.name, result.resourceUses).value_or(VK_SAMPLE_COUNT_1_BIT);
    result.async = rgn.async;
    // Dynamic depth bias and blend constants are set at BeginRendering from the declaration, but only for
    // a graphics node that actually builds a pipeline: a shaderless graphics node's PSODesc is a no-op.
    if (rgn.queueType == QueueType::GRAPHICS && !rgn.graphicsStages.empty())
    {
        result.dynamicDepthBias = rgn.psoDesc.rasterState.dynamicDepthBias;
        result.depthBiasConstant = rgn.psoDesc.rasterState.depthBiasConstant;
        result.depthBiasClamp = rgn.psoDesc.rasterState.depthBiasClamp;
        result.depthBiasSlope = rgn.psoDesc.rasterState.depthBiasSlope;
        result.dynamicBlendConstants = rgn.psoDesc.blendState.dynamicBlendConstants;
        result.blendConstants = rgn.psoDesc.blendState.blendConstants;
    }
    result.queueType = rgn.queueType;
    if (rgn.queueType == QueueType::COPY)
    {
        // Depth/stencil aspect copies on a non-graphics queue need maintenance10; remember the declaration
        // so the execution plan can keep this node on the graphics queue when the device lacks it.
        for (const ResolvedResourceUse& use : result.resourceUses)
        {
            if (use.kind != ResourceKind::IMAGE) continue;
            if (use.usage != ResourceUsage::TRANSFER_SOURCE && use.usage != ResourceUsage::TRANSFER_DEST) continue;
            if (IsDepthStencilFormat(use.format))
            {
                result.bCopyRequiresGraphicsQueue = true;
                break;
            }
        }
    }
    result.isRayTracing = (rgn.queueType == QueueType::RAY_TRACING);
    result.bindingPoint = (rgn.queueType == QueueType::COMPUTE)       ? VK_PIPELINE_BIND_POINT_COMPUTE
                          : (rgn.queueType == QueueType::RAY_TRACING) ? VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR
                                                                      : VK_PIPELINE_BIND_POINT_GRAPHICS;

    // Retrive and merge shader reflections
    std::vector<ShaderReflection> shaderReflections;
    std::vector<VkShaderModule> shaderModules;
    std::vector<std::uint64_t> shaderHashes;
    std::array<const ShaderAsset*, MAX_SHADER_STAGES> resolvedGraphicsShaders{};
    size_t declaredShaderIndex = 0;
    for (const auto& shaderKey : rgn.shaders)
    {
        const size_t currentIndex = declaredShaderIndex++;
        if (shaderKey.IsValid())
        {
            const auto* shaderAsset = ResolveShaderAsset(shaderKey);
            if (shaderAsset)
            {
                resolvedGraphicsShaders[currentIndex] = shaderAsset;
                shaderReflections.push_back(shaderAsset->shaderReflection);
                shaderModules.push_back(shaderAsset->shaderModule);
                shaderHashes.push_back(HashSpirv(shaderAsset->spirv));
            }
        }
    }
    // Ray tracing pipeline stages, in the order the RT builder expects (raygen, miss, hit).
    std::vector<VkShaderModule> rtShaderModules;
    for (const auto& shaderKey : rgn.rtShaders)
    {
        if (shaderKey.IsValid())
        {
            const auto* shaderAsset = ResolveShaderAsset(shaderKey);
            if (shaderAsset)
            {
                shaderReflections.push_back(shaderAsset->shaderReflection);
                shaderModules.push_back(shaderAsset->shaderModule);
                rtShaderModules.push_back(shaderAsset->shaderModule);
                shaderHashes.push_back(HashSpirv(shaderAsset->spirv));
            }
        }
    }
    // Graphics pipeline stages in the canonical order derived from reflection at AddNode. The declared
    // order of `shaderNames` is the author's; the stage each module implements is a property of the SPIR-V,
    // so the pipeline, the cache key and the stage-aware PSODesc conversion all read this order.
    std::vector<VkShaderModule> graphicsShaderModules;
    std::vector<std::uint64_t> graphicsShaderHashes;
    std::vector<VkShaderStageFlagBits> graphicsShaderStages;
    if (rgn.queueType == QueueType::GRAPHICS && !rgn.graphicsStages.empty())
    {
        for (const DerivedShaderStage& derived : rgn.graphicsStages)
        {
            if (derived.moduleIndex >= resolvedGraphicsShaders.size() ||
                resolvedGraphicsShaders[derived.moduleIndex] == nullptr)
            {
                throw std::runtime_error("Node '" + rgn.name +
                                         "' has a derived graphics stage layout naming a shader module that was "
                                         "not loaded.");
            }
            const ShaderAsset* shaderAsset = resolvedGraphicsShaders[derived.moduleIndex];
            graphicsShaderModules.push_back(shaderAsset->shaderModule);
            graphicsShaderHashes.push_back(HashSpirv(shaderAsset->spirv));
            graphicsShaderStages.push_back(derived.stage);
        }
    }
    result.execute = rgn.execute;
    if (shaderReflections.size() > 0)
    {
        // Validate the graphics pipeline state before any resource or descriptor is touched, so a bad
        // PSODesc fails at Build naming the node rather than at pipeline creation or, for the blend
        // attachment count, as an out-of-bounds read. The attachment-count contract and optional-feature
        // prerequisites apply to graphics nodes that have shaders: a shaderless graphics node builds no
        // pipeline, so its PSODesc is a no-op and reaches neither check.
        VkPhysicalDeviceProperties deviceProperties{};
        vkGetPhysicalDeviceProperties(m_services.device->GetPhysicalDevice(), &deviceProperties);
        const VkPhysicalDeviceSampleLocationsPropertiesEXT& deviceSampleLocations =
            m_services.device->GetSampleLocationProperties();
        // The per-sample-count grid maximum only feeds the 07610/07611 grid checks, and an invalid sample
        // count keeps the default so BuildPSODescVulkanState reports it with its own named error first.
        constexpr std::array<uint8_t, 7> kSampleCountValues{1, 2, 4, 8, 16, 32, 64};
        VkExtent2D nodeSampleLocationMaxGrid{.width = 16, .height = 16};
        if (std::find(kSampleCountValues.begin(), kSampleCountValues.end(), rgn.psoDesc.multisampleState.sampleCount) !=
            kSampleCountValues.end())
        {
            nodeSampleLocationMaxGrid = m_services.device->GetMaxSampleLocationGridSize(
                ToVkSampleCount(rgn.psoDesc.multisampleState.sampleCount));
        }
        const PSODescFeatureSupport psodFeatureSupport{
            .depthClamp = m_services.device->IsDepthClampEnabled(),
            .fillModeNonSolid = m_services.device->IsFillModeNonSolidEnabled(),
            .sampleRateShading = m_services.device->IsSampleRateShadingEnabled(),
            .independentBlend = m_services.device->IsIndependentBlendEnabled(),
            .logicOp = m_services.device->IsLogicOpEnabled(),
            .dualSrcBlend = m_services.device->IsDualSrcBlendEnabled(),
            .depthBiasClamp = m_services.device->IsDepthBiasClampEnabled(),
            .depthBounds = m_services.device->IsDepthBoundsEnabled(),
            .meshShader = m_services.device->IsMeshShaderEnabled(),
            .taskShader = m_services.device->IsTaskShaderEnabled(),
            .vertexInputDynamicState = m_services.device->IsVertexInputDynamicStateEnabled(),
            .maxVertexInputBindings = deviceProperties.limits.maxVertexInputBindings,
            .maxVertexInputAttributes = deviceProperties.limits.maxVertexInputAttributes,
            .maxVertexInputBindingStride = deviceProperties.limits.maxVertexInputBindingStride,
            .maxVertexInputAttributeOffset = deviceProperties.limits.maxVertexInputAttributeOffset,
            .sampleLocations = m_services.device->IsSampleLocationsEnabled(),
            // The device reports the coordinate range as a flat inclusive [min, max] pair applying to
            // both axes; the explicit braces keep the y bounds from being brace-elided to zero.
            .sampleLocationCoordinateRangeMin = {.x = deviceSampleLocations.sampleLocationCoordinateRange[0],
                                                 .y = deviceSampleLocations.sampleLocationCoordinateRange[0]},
            .sampleLocationCoordinateRangeMax = {.x = deviceSampleLocations.sampleLocationCoordinateRange[1],
                                                 .y = deviceSampleLocations.sampleLocationCoordinateRange[1]},
            .maxSampleLocationGridSize = nodeSampleLocationMaxGrid,
            .sampleLocationSubPixelBits = deviceSampleLocations.sampleLocationSubPixelBits,
            .sampleLocationSampleCounts = deviceSampleLocations.sampleLocationSampleCounts,
        };
        if (rgn.queueType == QueueType::GRAPHICS)
        {
            if (graphicsShaderModules.empty())
            {
                throw std::runtime_error("Node '" + rgn.name +
                                         "' has graphics shaders but no derived stage layout; declare its shaders "
                                         "through AddNode().");
            }
            PSODescVulkanState validatedState{};
            BuildPSODescVulkanState(rgn.psoDesc, rgn.name, validatedState, psodFeatureSupport, graphicsShaderStages);
            // Carry the graph-owned dynamic states from the validated declaration to record time. The
            // pipeline enables the canonical list; BeginRendering sets the declared values for the
            // graph-owned entries, and the node callback owns the rest.
            result.dynamicDepthBias = HasDynamicState(validatedState.dynamicStates, VK_DYNAMIC_STATE_DEPTH_BIAS);
            result.dynamicBlendConstants =
                HasDynamicState(validatedState.dynamicStates, VK_DYNAMIC_STATE_BLEND_CONSTANTS);
            result.dynamicVertexInput =
                HasDynamicState(validatedState.dynamicStates, VK_DYNAMIC_STATE_VERTEX_INPUT_EXT);
            if (result.dynamicVertexInput)
            {
                if (VkExt::vkCmdSetVertexInputEXT == nullptr)
                {
                    throw std::runtime_error(
                        "Node '" + rgn.name +
                        "' lists DynamicState::VERTEX_INPUT, but vkCmdSetVertexInputEXT was not resolved; the "
                        "device must enable VK_EXT_vertex_input_dynamic_state for a dynamic vertex input state.");
                }
                result.vertexInputBindings = validatedState.vertexInputLayout.bindings;
                result.vertexInputAttributes = validatedState.vertexInputLayout.attributes;
            }

            // The node's VERTEX_BUFFER roles are its declaration of the vertex buffers it draws from; the
            // pipeline's binding count is what the vertex shader expects. One role per binding keeps the
            // barriers and the pipeline declaration consistent, and a mismatch is a named Build error.
            const auto nVertexBufferUses = static_cast<std::size_t>(
                std::count_if(result.resourceUses.begin(), result.resourceUses.end(), [](const ResolvedResourceUse& use)
                              { return use.usage == ResourceUsage::VERTEX_BUFFER; }));
            const std::size_t nVertexBindings = validatedState.vertexInputLayout.bindings.size();
            if (nVertexBufferUses != nVertexBindings)
            {
                throw std::runtime_error(
                    "Node '" + rgn.name + "' declares " + std::to_string(nVertexBufferUses) +
                    " VERTEX_BUFFER use(s), but its vertex input has " + std::to_string(nVertexBindings) +
                    " binding(s); declare one VERTEX_BUFFER use per binding (VertexInputMode::NONE and a mesh "
                    "pipeline declare none).");
            }

            // The pipeline is only valid when each attribute format is a vertex-buffer format on this device;
            // the conversion validates the declaration, and this is the device-dependent half.
            for (const VkVertexInputAttributeDescription& attribute : validatedState.vertexInputLayout.attributes)
            {
                VkFormatProperties formatProperties{};
                vkGetPhysicalDeviceFormatProperties(m_services.device->GetPhysicalDevice(), attribute.format,
                                                    &formatProperties);
                if ((formatProperties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) == 0)
                {
                    throw std::runtime_error(
                        "Node '" + rgn.name + "' declares vertex attribute location " +
                        std::to_string(attribute.location) + " with format value " +
                        std::to_string(static_cast<uint32_t>(attribute.format)) +
                        ", for which this device does not report VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT; choose a "
                        "vertex-buffer format (VUID-VkVertexInputAttributeDescription-format-00623).");
                }
            }
        }

        ShaderReflection mergedReflection = MergeShaderReflections(shaderReflections);

        if (m_services.descriptorHeap == nullptr)
        {
            throw std::runtime_error(
                "Node '" + rgn.name +
                "' needs the descriptor heap, but RenderGraphServices::descriptorHeap is null: the graph path "
                "is heap-only (B1b) and this device was created without VK_EXT_descriptor_heap + "
                "VK_KHR_shader_untyped_pointers; request both extensions when creating the device (see "
                "docs/RenderDevice.md, Supported devices).");
        }
        if (rgn.queueType == QueueType::RAY_TRACING && !m_services.device->IsRayTracingPipelineEnabled())
        {
            throw std::runtime_error("Ray tracing node '" + rgn.name +
                                     "' requires the VK_KHR_ray_tracing_pipeline rayTracingPipeline feature; this "
                                     "device did not enable it. Request the extension (with "
                                     "VK_KHR_acceleration_structure and VK_KHR_deferred_host_operations) at device "
                                     "creation, or use a compute ray-query node.");
        }
        // M5 (#399): the graph binds acceleration structures through root data - a 64-bit device address
        // in PushData or an AllocateRoot slice, converted with OpConvertUToAccelerationStructureKHR -
        // not through a descriptor-heap AS slot. That representation is independent of the
        // implementation's acceleration-structure descriptor width (16 bytes on RADV, 8 on llvmpipe)
        // and needs only the device floor's shaderInt64 + bufferDeviceAddress. The tier checks above
        // (rayQuery/rayTracingPipeline/accelerationStructure) are the named capability decision: a device
        // that cannot expose an acceleration-structure read is rejected by AddNode before this point.
        if (!mergedReflection.descriptorBindings.empty())
        {
            throw std::runtime_error("Node '" + rgn.name +
                                     "' declares descriptor bindings; the graph path is heap-only since B1b. "
                                     "Convert the shaders to a .heap.slang variant.");
        }

        for (const ResolvedResourceUse& use : result.resourceUses)
        {
            // Per-execution resources are bound from the slot's ring at Execute (see Execute): an import
            // may be re-pointed between executions without a Build (#83), and a graph-owned transient has
            // one instance per slot, so a static descriptor written here would name slot 0's memory and
            // hand it to every other execution. Persistent graph-owned resources keep the static cache
            // because they are genuinely shared.
            if (IsPerExecutionResource(use.handle)) continue;
            const IGraphResource* pResource = ResolveResource(use.handle);
            const std::optional<HeapDescriptorSpec> spec = DescribeHeapDescriptor(use, pResource);
            if (!spec.has_value()) continue;
            const auto [it, inserted] = m_descriptorCache.try_emplace(spec->key);
            if (inserted)
            {
                it->second = AcquireHeapDescriptor(*spec);
            }
            StoreHeapIndex(result.heapIndices, use, pResource, it->second.index);
        }

        std::vector<VkPushConstantRange> pushConstantRanges;
        for (const auto& pcRange : mergedReflection.pushConstantRanges)
        {
            pushConstantRanges.push_back(
                {.stageFlags = pcRange.stageFlags, .offset = pcRange.offset, .size = pcRange.size});
        }
        result.heapPushRanges = pushConstantRanges;

        // Inspect the node's resolved resource uses to determine attachment formats.
        std::vector<VkFormat> colorAttachmentFormats;
        VkFormat depthAttachmentFormat = VK_FORMAT_UNDEFINED;
        for (const auto& resourceUse : rgn.resourceUses)
        {
            if (resourceUse.usage == ResourceUsage::COLOR_ATTACHMENT || resourceUse.usage == ResourceUsage::PRESENT)
            {
                // An imported image has no ResourceDesc, so its format comes from the resource. Without
                // this the render pass would be created for the default format and disagree with the
                // image it renders to (the swapchain's format for a present target).
                VkFormat format = resourceUse.format;
                if (format == VK_FORMAT_UNDEFINED)
                {
                    const IGraphResource* pResource = ResolveResource(resourceUse.handle);
                    if (pResource != nullptr && pResource->GetResourceKind() == ResourceKind::IMAGE)
                    {
                        format = static_cast<const IGraphImage*>(pResource)->GetImageFormat();
                    }
                }
                colorAttachmentFormats.push_back(format != VK_FORMAT_UNDEFINED ? format
                                                                               : VK_FORMAT_R16G16B16A16_SFLOAT);
            }
            else if (resourceUse.usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT)
            {
                depthAttachmentFormat =
                    resourceUse.format != VK_FORMAT_UNDEFINED ? resourceUse.format : VK_FORMAT_D32_SFLOAT;
            }
        }

        // A dynamic-rendering pipeline's color blend state has to cover every color attachment the
        // rendering info declares (VUID-VkGraphicsPipelineCreateInfo-renderPass-06055). The node's
        // attachmentCount is caller input, so name the mismatch here rather than letting Vulkan reject a
        // pipeline or - before the bound check above - letting a count above the arrays read past them.
        // This runs only for nodes with shaders, inside `shaderReflections.size() > 0`: shaderless
        // graphics nodes are no-ops and build no pipeline.
        if (rgn.queueType == QueueType::GRAPHICS &&
            rgn.psoDesc.blendState.attachmentCount != static_cast<uint32_t>(colorAttachmentFormats.size()))
        {
            throw std::runtime_error("Node '" + rgn.name + "' declares " +
                                     std::to_string(colorAttachmentFormats.size()) +
                                     " colour attachment(s), but PSODesc::blendState.attachmentCount is " +
                                     std::to_string(rgn.psoDesc.blendState.attachmentCount) +
                                     "; they must match because the dynamic-rendering pipeline's blend state "
                                     "must cover every colour attachment "
                                     "(VUID-VkGraphicsPipelineCreateInfo-renderPass-06055).");
        }

        // Specialization constants. The ids are validated against the node's merged reflection first:
        // the driver ignores map entries for constants a shader does not declare, so a typo would leave
        // that constant on its baked default and surface as a wrong number far from the cause. The width
        // comes from reflection rather than from the caller for the same reason.
        std::vector<VkSpecializationMapEntry> specializationEntries;
        std::vector<uint64_t> specializationValues;
        specializationEntries.reserve(rgn.specializationConstants.size());
        specializationValues.reserve(rgn.specializationConstants.size());
        for (const SpecializationValue& supplied : rgn.specializationConstants)
        {
            const auto& reflected = mergedReflection.specializationConstants;
            const auto it = std::find_if(reflected.begin(), reflected.end(),
                                         [&supplied](const auto& constant) { return constant.id == supplied.id; });
            if (it == reflected.end())
            {
                throw std::runtime_error("Node '" + rgn.name + "' supplies specialization constant " +
                                         std::to_string(supplied.id) + ", which none of its shaders declares.");
            }
            if (it->size == 0 || it->size > sizeof(uint64_t))
            {
                throw std::runtime_error("Node '" + rgn.name + "' supplies specialization constant " +
                                         std::to_string(supplied.id) + " whose reflected size (" +
                                         std::to_string(it->size) + " bytes) is not 1-8 bytes.");
            }
            VkSpecializationMapEntry entry{};
            entry.constantID = supplied.id;
            entry.offset = static_cast<uint32_t>(specializationValues.size() * sizeof(uint64_t));
            entry.size = it->size;
            specializationEntries.push_back(entry);
            specializationValues.push_back(supplied.value);
        }
        // The entries address the values as a fixed-stride blob, of which Vulkan reads `size` bytes per
        // entry. It has to outlive the pipeline-creation calls below, which is why it lives here.
        VkSpecializationInfo specializationInfo{};
        specializationInfo.mapEntryCount = static_cast<uint32_t>(specializationEntries.size());
        specializationInfo.pMapEntries = specializationEntries.empty() ? nullptr : specializationEntries.data();
        specializationInfo.dataSize = specializationValues.size() * sizeof(uint64_t);
        specializationInfo.pData = specializationValues.empty() ? nullptr : specializationValues.data();
        const VkSpecializationInfo* pSpecializationInfo = specializationEntries.empty() ? nullptr : &specializationInfo;

        // A combined depth/stencil attachment is recorded as both the depth and the stencil attachment in
        // `VkRenderingInfo`, so the dynamic-rendering pipeline must name its format in both fields
        // (`VUID-vkCmdDraw-dynamicRenderingUnusedAttachments-08917`); a depth-only format leaves the stencil
        // format undefined because no stencil attachment is recorded. The stencil format is derived from the
        // depth format, which the pipeline key already records.
        const VkFormat stencilAttachmentFormat =
            depthAttachmentFormat != VK_FORMAT_UNDEFINED && HasStencilAspect(depthAttachmentFormat)
                ? depthAttachmentFormat
                : VK_FORMAT_UNDEFINED;
        VkPipelineRenderingCreateInfo renderingInfo{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
            .colorAttachmentCount = static_cast<uint32_t>(colorAttachmentFormats.size()),
            .pColorAttachmentFormats = colorAttachmentFormats.empty() ? nullptr : colorAttachmentFormats.data(),
            .depthAttachmentFormat = depthAttachmentFormat,
            .stencilAttachmentFormat = stencilAttachmentFormat,
        };

        // Every GPU pipeline kind is cached on every input that changes its creation and on nothing
        // that is descriptor or layout state (#17). Graphics and compute were always cacheable; a
        // ray-tracing pipeline is too, because Build() destroys the compiled graph on every frame and a
        // node-owned pipeline would be freed while a non-blocking execution still binds it (#253). A
        // hit is borrowed either from the injected shared cache or from the per-builder fallback map,
        // so the compiled node must not destroy it.
        const bool bCacheable = rgn.queueType == QueueType::GRAPHICS || rgn.queueType == QueueType::COMPUTE ||
                                rgn.queueType == QueueType::RAY_TRACING;
        PipelineCache* pSharedPipelineCache = m_services.pipelineCache;
        const VkPipelineCache vkPipelineCache =
            pSharedPipelineCache != nullptr ? pSharedPipelineCache->GetVkPipelineCache() : VK_NULL_HANDLE;
        std::string pipelineKey;
        if (bCacheable)
        {
            // The stage layout is part of the key. A graphics node uses the canonical order derived from
            // reflection; compute and RT have fixed stages for their modules.
            std::vector<std::uint64_t> keyHashes = shaderHashes;
            std::vector<VkShaderStageFlagBits> keyStages;
            if (rgn.queueType == QueueType::GRAPHICS)
            {
                keyHashes = graphicsShaderHashes;
                keyStages = graphicsShaderStages;
            }
            else if (rgn.queueType == QueueType::COMPUTE)
            {
                keyStages.assign(keyHashes.size(), VK_SHADER_STAGE_COMPUTE_BIT);
            }
            else if (rgn.queueType == QueueType::RAY_TRACING)
            {
                constexpr std::array<VkShaderStageFlagBits, 3> kRtStages{
                    VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_MISS_BIT_KHR, VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR};
                for (size_t i = 0; i < rtShaderModules.size() && i < kRtStages.size(); ++i)
                {
                    keyStages.push_back(kRtStages[i]);
                }
            }
            pipelineKey = MakePipelineKey(rgn.queueType, keyHashes, keyStages, rgn.psoDesc, colorAttachmentFormats,
                                          depthAttachmentFormat, rgn.specializationConstants);
            VkPipeline cached = VK_NULL_HANDLE;
            if (pSharedPipelineCache != nullptr)
            {
                cached = pSharedPipelineCache->Find(pipelineKey);
            }
            else if (const auto it = m_pipelineCache.find(pipelineKey); it != m_pipelineCache.end())
            {
                cached = it->second;
            }
            if (cached != VK_NULL_HANDLE)
            {
                result.pipeline = cached;
                result.bOwnsPipeline = false;
            }
        }

        if (result.pipeline == VK_NULL_HANDLE && rgn.queueType == QueueType::GRAPHICS)
        {
            result.bindingPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            result.pipeline = CreatePipelineFromPSODesc(rgn.psoDesc, m_vkDevice, graphicsShaderModules, renderingInfo,
                                                        pSpecializationInfo, vkPipelineCache, psodFeatureSupport,
                                                        graphicsShaderStages);
        }
        else if (result.pipeline == VK_NULL_HANDLE && rgn.queueType == QueueType::COMPUTE)
        {
            result.bindingPoint = VK_PIPELINE_BIND_POINT_COMPUTE;
            VkPipelineShaderStageCreateInfo stageInfo{};
            stageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            stageInfo.module = shaderModules.front();
            stageInfo.pName = "main";
            stageInfo.pSpecializationInfo = pSpecializationInfo;
            VkPipelineCreateFlags2CreateInfo heapFlags{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
            heapFlags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
            VkComputePipelineCreateInfo pipelineInfo{};
            pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            pipelineInfo.pNext = &heapFlags;
            pipelineInfo.stage = stageInfo;
            pipelineInfo.layout = VK_NULL_HANDLE;
            VK_ASSERT(
                vkCreateComputePipelines(m_vkDevice, vkPipelineCache, 1, &pipelineInfo, nullptr, &result.pipeline));
        }
        if (rgn.queueType == QueueType::RAY_TRACING)
        {
            // Refused rather than ignored: the ray tracing pipeline path does not apply specialization
            // constants yet, and silently keeping the baked defaults is the failure this whole change
            // exists to remove. Tracked by #62.
            if (!rgn.specializationConstants.empty())
            {
                throw std::runtime_error("Ray tracing node '" + rgn.name +
                                         "' supplies specialization constants, which the ray tracing pipeline path "
                                         "does not apply yet (#62).");
            }
            result.bindingPoint = VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR;
            // A cache hit has a borrowed pipeline; the function then skips creation and only rebuilds the
            // node's shader binding table, which is per node rather than per pipeline.
            BuildRayTracingPipeline(result, rgn, rtShaderModules);

            // Trace extent: use the first storage image the node writes to.
            for (const auto& resourceUse : rgn.resourceUses)
            {
                if (resourceUse.usage == ResourceUsage::STORAGE_IMAGE && resourceUse.extent.width > 0)
                {
                    result.traceExtent = {resourceUse.extent.width, resourceUse.extent.height};
                    break;
                }
            }
        }
        if (bCacheable && result.pipeline != VK_NULL_HANDLE && result.bOwnsPipeline)
        {
            bool bAdoptedDuplicate = false;
            if (pSharedPipelineCache != nullptr)
            {
                // The cache owns the entry from here. A duplicate can only come from a concurrent Build
                // on another thread (the builder and the cache are single-threaded contracts), and the
                // duplicate we just created is ours to release.
                if (!pSharedPipelineCache->Insert(pipelineKey, result.pipeline))
                {
                    vkDestroyPipeline(m_vkDevice, result.pipeline, nullptr);
                    result.pipeline = pSharedPipelineCache->Find(pipelineKey);
                    if (result.pipeline == VK_NULL_HANDLE)
                    {
                        throw std::runtime_error("Node '" + rgn.name +
                                                 "' lost a pipeline-cache race for a key that then had no entry.");
                    }
                    bAdoptedDuplicate = true;
                }
            }
            else
            {
                m_pipelineCache.emplace(std::move(pipelineKey), result.pipeline);
            }
            result.bOwnsPipeline = false;

            // The ray-tracing binding table was written with the handle this node created. If the shared
            // cache raced and we adopted its entry instead, rewrite it from the pipeline the node will
            // actually bind. Unreached under the single-threaded contract, but the table must not name a
            // destroyed pipeline if that contract is ever relaxed.
            if (bAdoptedDuplicate && rgn.queueType == QueueType::RAY_TRACING)
            {
                BuildRayTracingPipeline(result, rgn, rtShaderModules);
            }
        }
    }

    releaseOnThrow.Commit();
    return result;
}

void RenderGraphBuilder::Impl::BuildRayTracingPipeline(CompiledRenderGraphNode& rgn, const RenderGraphNode& logicalNode,
                                                       const std::vector<VkShaderModule>& shaderModules)
{
    if (shaderModules.size() < 3)
    {
        throw std::runtime_error("Ray tracing node '" + logicalNode.name +
                                 "' needs raygen, miss and closest-hit shaders");
    }
    if (VkExt::vkCreateRayTracingPipelinesKHR == nullptr || VkExt::vkGetRayTracingShaderGroupHandlesKHR == nullptr ||
        VkExt::vkCmdTraceRaysKHR == nullptr)
    {
        throw std::runtime_error("Ray tracing node '" + logicalNode.name +
                                 "' needs the vkCreateRayTracingPipelinesKHR, "
                                 "vkGetRayTracingShaderGroupHandlesKHR and vkCmdTraceRaysKHR entry points, but they "
                                 "were not resolved; the device did not enable VK_KHR_ray_tracing_pipeline.");
    }

    // A cache hit arrives with the pipeline already borrowed, so only the per-node shader binding table
    // below has to be rebuilt. Creating a second pipeline here would give Build() a handle to destroy
    // while the cache owns the one the execution bound (#253).
    if (rgn.pipeline == VK_NULL_HANDLE)
    {
        RayTracingPipelineBuilder builder;
        builder.AddShaderModule(shaderModules[0], VK_SHADER_STAGE_RAYGEN_BIT_KHR)
            .AddShaderModule(shaderModules[1], VK_SHADER_STAGE_MISS_BIT_KHR)
            .AddShaderModule(shaderModules[2], VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR);

        builder.SetPipelineLayout(VK_NULL_HANDLE).SetMaxRecursionDepth(1);
        VkRayTracingPipelineCreateInfoKHR createInfo = builder.Build();
        // D11: an RT heap pipeline takes the heap flag and a null layout, like the graphics/compute ones.
        VkPipelineCreateFlags2CreateInfo heapFlags{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
        heapFlags.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
        createInfo.pNext = &heapFlags;
        createInfo.layout = VK_NULL_HANDLE;
        const VkPipelineCache vkPipelineCache =
            m_services.pipelineCache != nullptr ? m_services.pipelineCache->GetVkPipelineCache() : VK_NULL_HANDLE;
        VK_ASSERT(VkExt::vkCreateRayTracingPipelinesKHR(m_vkDevice, VK_NULL_HANDLE, vkPipelineCache, 1, &createInfo,
                                                        nullptr, &rgn.pipeline));
    }

    // ── Shader binding table ──────────────────────────────────────────────
    VkPhysicalDeviceRayTracingPipelinePropertiesKHR rtProps{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
    m_services.device->GetPhysicalDeviceProperties(rtProps);

    const uint32_t nHandleSize = rtProps.shaderGroupHandleSize;
    const uint32_t nHandleSizeAligned = AlignUp(nHandleSize, rtProps.shaderGroupHandleAlignment);

    // 1 raygen, 1 miss, 1 hit group.
    VkStridedDeviceAddressRegionKHR& rgenRegion = rgn.sbtRegions[0];
    VkStridedDeviceAddressRegionKHR& missRegion = rgn.sbtRegions[1];
    VkStridedDeviceAddressRegionKHR& hitRegion = rgn.sbtRegions[2];

    rgenRegion.stride = AlignUp(nHandleSizeAligned, rtProps.shaderGroupBaseAlignment);
    rgenRegion.size = rgenRegion.stride;
    missRegion.stride = nHandleSizeAligned;
    missRegion.size = AlignUp(nHandleSizeAligned, rtProps.shaderGroupBaseAlignment);
    hitRegion.stride = nHandleSizeAligned;
    hitRegion.size = AlignUp(nHandleSizeAligned, rtProps.shaderGroupBaseAlignment);

    const uint32_t sbtSize = rgenRegion.size + missRegion.size + hitRegion.size;
    const uint32_t nHandleCount = 3;
    // The handle count and the handle size are 32-bit; multiply in size_t so the allocation and the pointer
    // offsets below cannot wrap before they widen (bugprone-implicit-widening-of-multiplication-result,
    // the #124 class).
    std::vector<uint8_t> handles(static_cast<size_t>(nHandleCount) * nHandleSize);
    VK_ASSERT(VkExt::vkGetRayTracingShaderGroupHandlesKHR(m_vkDevice, rgn.pipeline, 0, nHandleCount, handles.size(),
                                                          handles.data()));

    std::unique_ptr<IGraphBuffer>& sbt = m_shaderBindingTables["SBT_" + logicalNode.name];
    if (!sbt)
    {
        sbt = m_services.resourceAllocator->CreateBuffer(
            sbtSize, VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            GraphMemoryUsage::CpuToGpu, "SBT_" + logicalNode.name, GraphBufferPool::ShaderBindingTable);
    }
    IGraphBuffer* pSBT = sbt.get();
    const VkDeviceAddress sbtAddress = m_services.device->GetBufferDeviceAddress(pSBT->buffer());
    rgenRegion.deviceAddress = sbtAddress;
    missRegion.deviceAddress = sbtAddress + rgenRegion.size;
    hitRegion.deviceAddress = sbtAddress + rgenRegion.size + missRegion.size;

    // A per-frame Build() with unchanged shader content must leave the table untouched: an execution
    // submitted by the previous Build may still be tracing from these bytes (#307). Only a changed
    // handle set needs a write, and that write must wait for the previous execution first. The first
    // build has no previous handles and therefore no execution to drain.
    const auto previousHandles = m_shaderBindingTableHandles.find(logicalNode.name);
    const bool bHandlesUnchanged =
        previousHandles != m_shaderBindingTableHandles.end() && previousHandles->second == handles;
    if (!bHandlesUnchanged)
    {
        if (previousHandles != m_shaderBindingTableHandles.end()) m_executor.WaitIdle();

        uint8_t* pMapped = static_cast<uint8_t*>(pSBT->Map());
        memcpy(pMapped, handles.data(), nHandleSize);
        memcpy(pMapped + rgenRegion.size, handles.data() + static_cast<size_t>(nHandleSize), nHandleSize);
        memcpy(pMapped + rgenRegion.size + missRegion.size, handles.data() + static_cast<size_t>(2) * nHandleSize,
               nHandleSize);
        pSBT->Unmap();
        m_shaderBindingTableHandles[logicalNode.name] = handles;
    }
}

namespace
{
/// @param usage A use's semantic role.
/// @return True when the role makes the image an attachment of the node's framebuffer.
bool IsAttachmentUsage(ResourceUsage usage)
{
    return usage == ResourceUsage::COLOR_ATTACHMENT || usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT ||
           usage == ResourceUsage::PRESENT || usage == ResourceUsage::RESOLVE_ATTACHMENT ||
           usage == ResourceUsage::INPUT_ATTACHMENT;
}

/// @param usage A use's semantic role.
/// @return True when the graph records the image in `VkRenderingInfo` (as an attachment or as a resolve
///         target's `resolveImageView`), where one mip level and one layer are attached through a
///         single-mip, single-layer view.
bool IsRenderedAttachmentUsage(ResourceUsage usage)
{
    return usage == ResourceUsage::COLOR_ATTACHMENT || usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT ||
           usage == ResourceUsage::PRESENT || usage == ResourceUsage::RESOLVE_ATTACHMENT;
}

/// Check that a rendered attachment use covers exactly one mip level and one array layer.
///
/// Without `imageRange` the graph attaches the image's whole-image view, so a multi-mip image would hand
/// `vkCmdBeginRendering` a view covering several mip levels - invalid because dynamic rendering requires an
/// attachment view to cover a single mip level (`VUID-VkRenderingAttachmentInfo-imageView-12486`) - and a
/// multi-layer image would attach a multi-layer view while `VkRenderingInfo::layerCount` is 1, silently
/// rendering only layer 0 while every barrier covers the array (#404, M12a). M12b lets a graph-owned image
/// declare an `imageRange` selecting one mip and one layer, for which the graph attaches a per-use view; an
/// imported image keeps the whole-image-view path, so its declared range cannot narrow more than the image.
///
/// @param nodeName    Node declaring the attachment; named in the message.
/// @param use         The attachment use; names the image and its role.
/// @param mipLevels   The image's mip level count.
/// @param arrayLayers The image's array layer count.
/// @param bImported   True when the image is imported and the caller supplies its whole-image view.
/// @throws std::runtime_error if the attachment's effective range does not cover exactly one mip level and one
///         array layer, or if it needs a per-use view on an imported image.
void ValidateAttachmentImageShape(const std::string& nodeName, const ResolvedResourceUse& use, uint32_t mipLevels,
                                  uint32_t arrayLayers, bool bImported)
{
    if (!IsRenderedAttachmentUsage(use.usage) || use.kind != ResourceKind::IMAGE) return;

    const ImageSubresourceRange effective =
        use.imageRange.has_value()
            ? *use.imageRange
            : ImageSubresourceRange{.baseMip = 0, .mipCount = mipLevels, .baseLayer = 0, .layerCount = arrayLayers};
    const bool bWholeImageView =
        !use.imageRange.has_value() || IsWholeImageSubresourceRange(effective, mipLevels, arrayLayers);

    if (effective.mipCount != 1)
    {
        if (!use.imageRange.has_value())
        {
            throw std::runtime_error(
                "Node '" + nodeName + "' attaches image '" + use.handle + "' as " + NameOf(use.usage) +
                ", but the image has " + std::to_string(mipLevels) +
                " mip levels. The graph attaches the image's whole-image view when imageRange is unset, and "
                "dynamic rendering requires an attachment view to cover a single mip level "
                "(VUID-VkRenderingAttachmentInfo-imageView-12486); set imageRange to a single mip level for a "
                "graph-owned image, declare mips = 1, or import a single-mip image (#404).");
        }
        throw std::runtime_error(
            "Node '" + nodeName + "' attaches image '" + use.handle + "' as " + NameOf(use.usage) +
            " with imageRange mips [" + std::to_string(effective.baseMip) + ", " +
            std::to_string(effective.baseMip + effective.mipCount) +
            "), but dynamic rendering requires an attachment view to cover a single mip level "
            "(VUID-VkRenderingAttachmentInfo-imageView-12486). Set imageRange.mipCount = 1, or leave imageRange "
            "unset for a single-mip image (#404).");
    }
    if (effective.layerCount != 1)
    {
        if (!use.imageRange.has_value())
        {
            throw std::runtime_error(
                "Node '" + nodeName + "' attaches image '" + use.handle + "' as " + NameOf(use.usage) +
                ", but the image has " + std::to_string(arrayLayers) +
                " array layers. The graph attaches the image's whole-image view when imageRange is unset and "
                "renders VkRenderingInfo::layerCount = 1, so only layer 0 would be written while every barrier "
                "covers all layers; set imageRange to a single array layer for a graph-owned image, declare "
                "layers = 1, or import a single-layer image (#404).");
        }
        throw std::runtime_error(
            "Node '" + nodeName + "' attaches image '" + use.handle + "' as " + NameOf(use.usage) +
            " with imageRange layers [" + std::to_string(effective.baseLayer) + ", " +
            std::to_string(effective.baseLayer + effective.layerCount) +
            "), but the graph renders VkRenderingInfo::layerCount = 1 and attaches one single-layer view. Set "
            "imageRange.layerCount = 1, or leave imageRange unset for a single-layer image (#404).");
    }
    if (bImported && !bWholeImageView)
    {
        throw std::runtime_error(
            "Node '" + nodeName + "' attaches imported image '" + use.handle + "' as " + NameOf(use.usage) +
            " with a partial imageRange. The graph attaches the caller's whole-image view for an imported image "
            "and does not create per-subresource views on caller-owned images (#404 follow-up); import one image "
            "per mip or layer, or use a single-mip, single-layer image for an attachment.");
    }
}

/// Format a `VkSampleCountFlags` mask as the sample counts it names, for diagnostics.
/// @param counts Sample-count mask to describe.
/// @return Comma-separated sample counts, or `none` when the mask is zero.
std::string FormatSampleCounts(VkSampleCountFlags counts)
{
    std::string sCounts;
    constexpr std::array<VkSampleCountFlagBits, 7> kAllCounts{
        VK_SAMPLE_COUNT_1_BIT,  VK_SAMPLE_COUNT_2_BIT,  VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_8_BIT,
        VK_SAMPLE_COUNT_16_BIT, VK_SAMPLE_COUNT_32_BIT, VK_SAMPLE_COUNT_64_BIT};
    for (const VkSampleCountFlagBits count : kAllCounts)
    {
        if ((counts & count) == 0) continue;
        if (!sCounts.empty()) sCounts += ", ";
        sCounts += std::to_string(SampleCountValue(count));
    }
    return sCounts.empty() ? "none" : sCounts;
}

/// Reject a format/usage/sample-count combination this device does not support.
/// @param subject        Caller and resource being validated, ending in a colon or "but ".
/// @param physicalDevice Device whose image format support decides.
/// @param format         Image format.
/// @param usage          Usage flags the image is created with.
/// @param sampleCount    Sample count the image is created with.
/// @throws std::runtime_error if the format/usage combination is unsupported or does not list `sampleCount`.
void ValidateImageSampleSupport(const std::string& subject, VkPhysicalDevice physicalDevice, VkFormat format,
                                VkImageUsageFlags usage, VkSampleCountFlagBits sampleCount)
{
    const std::string sSample = std::to_string(static_cast<uint32_t>(SampleCountValue(sampleCount))) + " (" +
                                NameOfSampleCount(sampleCount) + ")";
    if (!IsValidSampleCount(sampleCount))
    {
        throw std::runtime_error(subject + "sampleCount " + sSample +
                                 " is not a Vulkan sample count (1, 2, 4, 8, 16, 32 or 64).");
    }
    const VkSampleCountFlags supported = QueryOptimalTilingImageSampleCounts(physicalDevice, format, usage);
    if (supported == 0)
    {
        throw std::runtime_error(subject + "format " + std::to_string(static_cast<int>(format)) +
                                 " is not supported for 2D optimal-tiling images with usage flags " +
                                 std::to_string(static_cast<uint32_t>(usage)) +
                                 " on this device (vkGetPhysicalDeviceImageFormatProperties2 reported no supported "
                                 "sample counts).");
    }
    if ((supported & sampleCount) == 0)
    {
        throw std::runtime_error(subject + "format " + std::to_string(static_cast<int>(format)) +
                                 " does not support sampleCount " + sSample + " with usage flags " +
                                 std::to_string(static_cast<uint32_t>(usage)) +
                                 " on this device; supported sample counts: " + FormatSampleCounts(supported) + ".");
    }
}

/// The allocation usage a semantic role requires, and the kinds that admit it.
///
/// A role selects a barrier policy, but it also promises something about the allocation: `STORAGE_IMAGE`
/// needs the image created with `STORAGE_BIT`, `UNIFORM_BUFFER` needs `UNIFORM_BUFFER_BIT`. Declaring the
/// role without the bit reaches the driver as an invalid usage for the resource, so the pair is checked
/// against the declaration here (#128).
struct UsageAllocationRequirement
{
    bool bBuffer = false;               ///< The role is valid for a buffer.
    bool bImage = false;                ///< The role is valid for an image.
    const char* bufferFlagName = "";    ///< Symbolic name of the buffer bit, for messages.
    VkBufferUsageFlags bufferFlag = 0;  ///< Bit a buffer must carry.
    const char* imageFlagName = "";     ///< Symbolic name of the image bit, for messages.
    VkImageUsageFlags imageFlag = 0;    ///< Bit an image must carry.
};

/// @param usage The role a node declares.
/// @return What it requires of an allocation, or nothing when the role carries no allocation flag
///         (payloads, push constants) and therefore has nothing to check.
std::optional<UsageAllocationRequirement> GetUsageAllocationRequirement(ResourceUsage usage)
{
    switch (usage)
    {
        case ResourceUsage::SAMPLED:
            return UsageAllocationRequirement{
                .bImage = true, .imageFlagName = "VK_IMAGE_USAGE_SAMPLED_BIT", .imageFlag = VK_IMAGE_USAGE_SAMPLED_BIT};
        case ResourceUsage::STORAGE_IMAGE:
            return UsageAllocationRequirement{
                .bImage = true, .imageFlagName = "VK_IMAGE_USAGE_STORAGE_BIT", .imageFlag = VK_IMAGE_USAGE_STORAGE_BIT};
        case ResourceUsage::COLOR_ATTACHMENT:
            return UsageAllocationRequirement{.bImage = true,
                                              .imageFlagName = "VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT",
                                              .imageFlag = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
        case ResourceUsage::DEPTH_STENCIL_ATTACHMENT:
            return UsageAllocationRequirement{.bImage = true,
                                              .imageFlagName = "VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT",
                                              .imageFlag = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
        case ResourceUsage::INPUT_ATTACHMENT:
            return UsageAllocationRequirement{.bImage = true,
                                              .imageFlagName = "VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT",
                                              .imageFlag = VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT};
        case ResourceUsage::RESOLVE_ATTACHMENT:
            // Which attachment bit the target needs depends on its paired source's role, so the bit is
            // checked by resolve-pairing validation at Build/Execute rather than from the use alone.
            return UsageAllocationRequirement{.bImage = true};
        case ResourceUsage::PRESENT:
            return UsageAllocationRequirement{.bImage = true,
                                              .imageFlagName = "VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT",
                                              .imageFlag = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
        case ResourceUsage::UNIFORM_BUFFER:
            return UsageAllocationRequirement{.bBuffer = true,
                                              .bufferFlagName = "VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT",
                                              .bufferFlag = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
        case ResourceUsage::STORAGE_BUFFER:
            return UsageAllocationRequirement{.bBuffer = true,
                                              .bufferFlagName = "VK_BUFFER_USAGE_STORAGE_BUFFER_BIT",
                                              .bufferFlag = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
        case ResourceUsage::VERTEX_BUFFER:
            return UsageAllocationRequirement{.bBuffer = true,
                                              .bufferFlagName = "VK_BUFFER_USAGE_VERTEX_BUFFER_BIT",
                                              .bufferFlag = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
        case ResourceUsage::INDEX_BUFFER:
            return UsageAllocationRequirement{.bBuffer = true,
                                              .bufferFlagName = "VK_BUFFER_USAGE_INDEX_BUFFER_BIT",
                                              .bufferFlag = VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
        case ResourceUsage::INDIRECT_BUFFER:
        case ResourceUsage::DRAW_COMMAND_BUFFER:
            return UsageAllocationRequirement{.bBuffer = true,
                                              .bufferFlagName = "VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT",
                                              .bufferFlag = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
        case ResourceUsage::TRANSFER_SOURCE:
            return UsageAllocationRequirement{.bBuffer = true,
                                              .bImage = true,
                                              .bufferFlagName = "VK_BUFFER_USAGE_TRANSFER_SRC_BIT",
                                              .bufferFlag = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                              .imageFlagName = "VK_IMAGE_USAGE_TRANSFER_SRC_BIT",
                                              .imageFlag = VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        case ResourceUsage::TRANSFER_DEST:
            return UsageAllocationRequirement{.bBuffer = true,
                                              .bImage = true,
                                              .bufferFlagName = "VK_BUFFER_USAGE_TRANSFER_DST_BIT",
                                              .bufferFlag = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                              .imageFlagName = "VK_IMAGE_USAGE_TRANSFER_DST_BIT",
                                              .imageFlag = VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        case ResourceUsage::ACCEL_STRUCTURE:
        case ResourceUsage::TASK_PAYLOAD:
        case ResourceUsage::MESH_PAYLOAD:
        case ResourceUsage::WORKGRAPH_NODE:
        case ResourceUsage::PUSH_CONSTANTS:
            return std::nullopt;
    }
    return std::nullopt;
}

/// @param kind A resource kind.
/// @return Its lower-case name, for messages.
const char* NameOfKind(ResourceKind kind)
{
    switch (kind)
    {
        case ResourceKind::BUFFER:
            return "buffer";
        case ResourceKind::IMAGE:
            return "image";
        case ResourceKind::ACCELERATION_STRUCTURE:
            return "acceleration structure";
        case ResourceKind::SAMPLER:
            return "sampler";
    }
    return "(unknown kind)";
}

/// @param kind A resource kind.
/// @return The indefinite article that reads correctly before `NameOfKind(kind)`.
const char* ArticleForKind(ResourceKind kind)
{
    return (kind == ResourceKind::IMAGE || kind == ResourceKind::ACCELERATION_STRUCTURE) ? "an " : "a ";
}

/// @param resource An imported resource.
/// @return The kind a use has to declare for it.
ResourceKind KindOfResource(const IGraphResource* resource)
{
    switch (resource->GetResourceKind())
    {
        case ResourceKind::BUFFER:
        case ResourceKind::IMAGE:
        case ResourceKind::ACCELERATION_STRUCTURE:
            return resource->GetResourceKind();
        case ResourceKind::SAMPLER:
            break;
    }
    throw std::runtime_error("The imported resource is neither a buffer, an image nor an acceleration structure.");
}

/// Check a use against the resource it names (#128).
///
/// @param nodeName Node declaring the use, for the message.
/// @param use      The use.
/// @param desc     The declared resource's description, or nothing when the resource is imported.
/// @param imported The imported resource, or null when the resource is declared.
void ValidateUseAgainstResource(const std::string& nodeName, const ResourceUse& use,
                                const std::optional<ResourceDesc>& desc, const IGraphResource* imported,
                                QueueType queueType)
{
    ResourceKind resourceKind = ResourceKind::BUFFER;
    if (desc.has_value())
    {
        resourceKind = std::holds_alternative<BufferResourceDesc>(*desc) ? ResourceKind::BUFFER : ResourceKind::IMAGE;
    }
    else if (imported != nullptr)
    {
        resourceKind = KindOfResource(imported);
    }

    // U1: the kind a use declares must be the kind the resource actually is.
    if (use.kind != resourceKind)
    {
        throw std::runtime_error("Node '" + nodeName + "' uses resource '" + use.handle + "' as " +
                                 ArticleForKind(use.kind) + NameOfKind(use.kind) + ", but the resource is " +
                                 ArticleForKind(resourceKind) + NameOfKind(resourceKind) + ".");
    }

    // The declaration has to say *which* write it means (#152): a shader store and a host write need different
    // barrier scopes, and the graph cannot tell them apart from the node's queue type - a GPU node may map a
    // buffer. These three checks are what makes that distinction reliable rather than a convention.
    if (use.io == ResourceIOType::HOST_WRITE)
    {
        if (resourceKind == ResourceKind::IMAGE)
        {
            throw std::runtime_error("Node '" + nodeName + "' declares HOST_WRITE of image '" + use.handle +
                                     "'. This engine has no host write to an image: write a staging buffer and "
                                     "copy from it with TRANSFER_DEST.");
        }
        if (desc.has_value())
        {
            // A two-value allowlist on purpose. The `Auto*` modes resolve at allocation time, and this check
            // runs before anything is allocated - so it cannot know whether the allocator would pick host-visible
            // memory. A buffer whose host visibility the barrier will rely on should say `CpuToGpu`, which puts
            // the property in the declaration rather than in the allocator's choice. This two-value set is the
            // graph's contract even where an allocator maps another value to host-visible memory.
            const auto& bufferDesc = std::get<BufferResourceDesc>(*desc);
            if (bufferDesc.memoryProperties != GraphMemoryUsage::CpuToGpu &&
                bufferDesc.memoryProperties != GraphMemoryUsage::CpuOnly)
            {
                throw std::runtime_error("Node '" + nodeName + "' declares HOST_WRITE of buffer '" + use.handle +
                                         "', but its declared memory usage is not one of the graph's host-visible "
                                         "usages. A host write needs GraphMemoryUsage::CpuToGpu or "
                                         "GraphMemoryUsage::CpuOnly.");
            }
        }
    }
    else if (queueType == QueueType::CPU && use.io == ResourceIOType::WRITE)
    {
        // Both kinds, because the argument is the same for both and stronger for an image: a CPU node has no
        // command buffer, and this engine has no host image write at all - so a CPU node's `WRITE` of an image
        // can only mean nothing, while it still marks the resource written for the lifetime check (#155).
        if (resourceKind == ResourceKind::IMAGE)
        {
            throw std::runtime_error("Node '" + nodeName + "' is a CPU node and declares WRITE of image '" +
                                     use.handle +
                                     "'. This engine has no host image write: write a staging buffer and copy "
                                     "from it with TRANSFER_DEST.");
        }
        throw std::runtime_error("Node '" + nodeName + "' is a CPU node and declares WRITE of buffer '" + use.handle +
                                 "'. A CPU node writes through the host, so declare HOST_WRITE: WRITE means a "
                                 "shader store, and the host write would be in no barrier's source scope.");
    }

    // U2: the role must admit that kind, and a declared resource must carry the allocation bit it implies.
    const std::optional<UsageAllocationRequirement> requirement = GetUsageAllocationRequirement(use.usage);
    if (!requirement.has_value()) return;

    const bool bAdmitsKind = resourceKind == ResourceKind::BUFFER ? requirement->bBuffer : requirement->bImage;
    if (!bAdmitsKind)
    {
        throw std::runtime_error("Node '" + nodeName + "' uses " + NameOfKind(resourceKind) + " '" + use.handle +
                                 "' with usage " + NameOf(use.usage) + ", which is not a " + NameOfKind(resourceKind) +
                                 " usage.");
    }

    // An imported resource carries no desc, so its usage flags are the caller's promise; the kind checks
    // above are what the graph can verify for it.
    if (!desc.has_value()) return;

    if (resourceKind == ResourceKind::BUFFER)
    {
        const auto& bufferDesc = std::get<BufferResourceDesc>(*desc);
        if (requirement->bufferFlag != 0 && (bufferDesc.usage & requirement->bufferFlag) == 0)
        {
            throw std::runtime_error("Node '" + nodeName + "' uses buffer '" + use.handle + "' as " +
                                     NameOf(use.usage) + ", but it was declared without " +
                                     requirement->bufferFlagName + ".");
        }
    }
    else
    {
        const auto& imageDesc = std::get<ImageResourceDesc>(*desc);
        // A role with no fixed attachment bit (RESOLVE_ATTACHMENT) checks its role-dependent bit in
        // `ValidateNodeResolveAttachments`, where the paired source's role is known.
        if (requirement->imageFlag != 0 && (imageDesc.usage & requirement->imageFlag) == 0)
        {
            throw std::runtime_error("Node '" + nodeName + "' uses image '" + use.handle + "' as " + NameOf(use.usage) +
                                     ", but it was declared without " + requirement->imageFlagName + ".");
        }
    }
}
}  // namespace

std::pair<uint32_t, uint32_t> RenderGraphBuilder::Impl::ResolveImageMipAndLayerCounts(
    const ResourceHandle& handle) const
{
    // Imported first, matching `ResolveResource`: an import wins over a declaration of the same handle.
    if (const auto it = m_importedResources.find(handle); it != m_importedResources.end() && it->second != nullptr &&
                                                          it->second->GetResourceKind() == ResourceKind::IMAGE)
    {
        const auto* pImage = static_cast<const IGraphImage*>(it->second);
        return {pImage->GetImageMipCount(), pImage->GetImageLayerCount()};
    }
    if (const std::optional<ResourceDesc> desc = GetResourceDesc(handle); desc.has_value())
    {
        if (const auto* pImageDesc = std::get_if<ImageResourceDesc>(&*desc))
        {
            return {pImageDesc->mips, pImageDesc->layers};
        }
    }
    return {1, 1};
}

VkFormat RenderGraphBuilder::Impl::ResolveImageFormat(const ResourceHandle& handle) const
{
    // Imported first, matching `ResolveResource`: an import wins over a declaration of the same handle.
    if (const auto it = m_importedResources.find(handle); it != m_importedResources.end() && it->second != nullptr &&
                                                          it->second->GetResourceKind() == ResourceKind::IMAGE)
    {
        return static_cast<const IGraphImage*>(it->second)->GetImageFormat();
    }
    if (const std::optional<ResourceDesc> desc = GetResourceDesc(handle); desc.has_value())
    {
        if (const auto* pImageDesc = std::get_if<ImageResourceDesc>(&*desc))
        {
            return pImageDesc->format;
        }
    }
    return VK_FORMAT_UNDEFINED;
}

VkExtent2D RenderGraphBuilder::Impl::ResolveImageExtent(const ResourceHandle& handle) const
{
    // Imported first, matching `ResolveResource`: an import wins over a declaration of the same handle.
    if (const auto it = m_importedResources.find(handle); it != m_importedResources.end() && it->second != nullptr &&
                                                          it->second->GetResourceKind() == ResourceKind::IMAGE)
    {
        return static_cast<const IGraphImage*>(it->second)->GetImageExtent();
    }
    if (const std::optional<ResourceDesc> desc = GetResourceDesc(handle); desc.has_value())
    {
        if (const auto* pImageDesc = std::get_if<ImageResourceDesc>(&*desc))
        {
            return pImageDesc->extent;
        }
    }
    return {0, 0};
}

VkSampleCountFlagBits RenderGraphBuilder::Impl::ResolveImageSampleCount(const ResourceHandle& handle) const
{
    // Imported first, matching `ResolveResource`: an import wins over a declaration of the same handle.
    if (const auto it = m_importedResources.find(handle); it != m_importedResources.end() && it->second != nullptr &&
                                                          it->second->GetResourceKind() == ResourceKind::IMAGE)
    {
        return static_cast<const IGraphImage*>(it->second)->GetImageSampleCount();
    }
    if (const std::optional<ResourceDesc> desc = GetResourceDesc(handle); desc.has_value())
    {
        if (const auto* pImageDesc = std::get_if<ImageResourceDesc>(&*desc))
        {
            return pImageDesc->sampleCount;
        }
    }
    return VK_SAMPLE_COUNT_1_BIT;
}

void RenderGraphBuilder::Impl::ValidateNodeImageSubresourceRanges(const std::string& nodeName,
                                                                  const std::vector<ResolvedResourceUse>& uses) const
{
    for (const ResolvedResourceUse& use : uses)
    {
        if (!use.imageRange.has_value()) continue;
        if (use.kind != ResourceKind::IMAGE)
        {
            throw std::runtime_error("Node '" + nodeName + "' sets imageRange on resource '" + use.handle +
                                     "', but it uses the resource as " + ArticleForKind(use.kind) +
                                     NameOfKind(use.kind) + "; only images have mip levels and array layers.");
        }
        const auto [mipLevels, arrayLayers] = ResolveImageMipAndLayerCounts(use.handle);
        ValidateImageSubresourceRange(nodeName, use.handle, *use.imageRange, mipLevels, arrayLayers);

        // A partial range on a sampled/storage use binds a per-use view derived from the image's whole-image
        // view create info. Graph-owned views are always 2D or 2D-array; an imported image's caller-supplied
        // view could be a cube or another type that a partial range cannot narrow.
        const bool bWholeRange = IsWholeImageSubresourceRange(*use.imageRange, mipLevels, arrayLayers);
        if (bWholeRange) continue;
        if (use.usage != ResourceUsage::SAMPLED && use.usage != ResourceUsage::STORAGE_IMAGE) continue;
        const auto imported = m_importedResources.find(use.handle);
        if (imported == m_importedResources.end() || imported->second == nullptr ||
            imported->second->GetResourceKind() != ResourceKind::IMAGE)
        {
            continue;
        }
        const VkImageViewType viewType =
            static_cast<const IGraphImage*>(imported->second)->GetImageViewCreateInfo().viewType;
        if (viewType != VK_IMAGE_VIEW_TYPE_2D && viewType != VK_IMAGE_VIEW_TYPE_2D_ARRAY)
        {
            throw std::runtime_error(
                "Node '" + nodeName + "' uses imported image '" + use.handle + "' as " + NameOf(use.usage) +
                " over a partial imageRange, but the imported image's view is not a 2D or 2D-array view, so a "
                "per-subresource view cannot be derived from it. Use the whole image or import a 2D image.");
        }
    }
}

void RenderGraphBuilder::Impl::ValidateNodeAttachmentImageShapes(const std::string& nodeName,
                                                                 const std::vector<ResolvedResourceUse>& uses) const
{
    // Range bounds first: the attachment shape check below reads the effective range and assumes it is
    // inside the image.
    ValidateNodeImageSubresourceRanges(nodeName, uses);
    for (const ResolvedResourceUse& use : uses)
    {
        if (!IsRenderedAttachmentUsage(use.usage) || use.kind != ResourceKind::IMAGE) continue;
        const auto [mipLevels, arrayLayers] = ResolveImageMipAndLayerCounts(use.handle);
        ValidateAttachmentImageShape(nodeName, use, mipLevels, arrayLayers, IsImportedResource(use.handle));
    }
}

std::optional<VkSampleCountFlagBits> RenderGraphBuilder::Impl::CommonAttachmentSampleCount(
    const std::string& nodeName, const std::vector<ResolvedResourceUse>& uses) const
{
    const ResolvedResourceUse* pFirstAttachment = nullptr;
    VkSampleCountFlagBits firstSampleCount = VK_SAMPLE_COUNT_1_BIT;
    for (const ResolvedResourceUse& use : uses)
    {
        if (use.kind != ResourceKind::IMAGE) continue;
        if (use.usage != ResourceUsage::COLOR_ATTACHMENT && use.usage != ResourceUsage::DEPTH_STENCIL_ATTACHMENT &&
            use.usage != ResourceUsage::PRESENT)
        {
            continue;
        }
        const VkSampleCountFlagBits sampleCount = ResolveImageSampleCount(use.handle);
        if (pFirstAttachment == nullptr)
        {
            pFirstAttachment = &use;
            firstSampleCount = sampleCount;
            continue;
        }
        if (sampleCount != firstSampleCount)
        {
            throw std::runtime_error(
                "Node '" + nodeName + "' renders attachment '" + pFirstAttachment->handle + "' with sampleCount " +
                std::to_string(SampleCountValue(firstSampleCount)) + " (" + NameOfSampleCount(firstSampleCount) +
                ") and attachment '" + use.handle + "' with sampleCount " +
                std::to_string(SampleCountValue(sampleCount)) + " (" + NameOfSampleCount(sampleCount) +
                "); every colour, depth and stencil attachment of one dynamic-rendering instance must share one "
                "sample count (VUID-VkRenderingInfo-multisampledRenderToSingleSampled-06857). Declare them with the "
                "same ImageResourceDesc::sampleCount.");
        }
    }
    if (pFirstAttachment == nullptr) return std::nullopt;
    return firstSampleCount;
}

void RenderGraphBuilder::Impl::ValidateNodeAttachmentSampleCounts(
    const std::string& nodeName, const std::vector<ResolvedResourceUse>& uses,
    std::optional<uint8_t> pipelineSampleCount, std::optional<VkSampleCountFlagBits> expectedSampleCount) const
{
    const std::optional<VkSampleCountFlagBits> commonSampleCount = CommonAttachmentSampleCount(nodeName, uses);
    if (!commonSampleCount.has_value()) return;

    const uint8_t nAttachmentSamples = SampleCountValue(*commonSampleCount);
    if (expectedSampleCount.has_value() && *expectedSampleCount != *commonSampleCount)
    {
        throw std::runtime_error(
            "Node '" + nodeName + "' was compiled for " + std::to_string(SampleCountValue(*expectedSampleCount)) +
            "x attachments, but its rendered attachments now report sampleCount " + std::to_string(nAttachmentSamples) +
            " (" + NameOfSampleCount(*commonSampleCount) +
            "); an imported attachment re-pointed to a different sample count does not match the compiled "
            "pipeline, so re-point it before Build() or rebuild the graph with Build().");
    }
    if (!pipelineSampleCount.has_value()) return;

    // An invalid `sampleCount` keeps its established `std::invalid_argument` diagnosis from
    // `BuildPSODescVulkanState`; only a valid count that disagrees with the attachments is a mismatch here.
    const bool bValidPipelineSampleCount = *pipelineSampleCount == 1 || *pipelineSampleCount == 2 ||
                                           *pipelineSampleCount == 4 || *pipelineSampleCount == 8 ||
                                           *pipelineSampleCount == 16 || *pipelineSampleCount == 32 ||
                                           *pipelineSampleCount == 64;
    if (!bValidPipelineSampleCount || *pipelineSampleCount == nAttachmentSamples) return;

    std::string sAttachments;
    for (const ResolvedResourceUse& use : uses)
    {
        if (use.kind != ResourceKind::IMAGE) continue;
        if (use.usage != ResourceUsage::COLOR_ATTACHMENT && use.usage != ResourceUsage::DEPTH_STENCIL_ATTACHMENT &&
            use.usage != ResourceUsage::PRESENT)
        {
            continue;
        }
        if (!sAttachments.empty()) sAttachments += ", ";
        sAttachments += "'" + use.handle + "'";
    }
    throw std::runtime_error(
        "Node '" + nodeName + "' binds a graphics pipeline with PSODesc::multisampleState.sampleCount = " +
        std::to_string(*pipelineSampleCount) + ", but its rendered attachment(s) " + sAttachments +
        " use sampleCount " + std::to_string(nAttachmentSamples) + " (" + NameOfSampleCount(*commonSampleCount) +
        "); a pipeline's rasterizationSamples must equal every colour, depth and stencil attachment's sample "
        "count (VUID-vkCmdDraw-multisampledRenderToSingleSampled-07285, -07286 and -07287). Set "
        "PSODesc::multisampleState.sampleCount to " +
        std::to_string(nAttachmentSamples) + ".");
}

void RenderGraphBuilder::Impl::ValidateNodeAttachmentSampleSupport(const std::string& nodeName,
                                                                   const std::vector<ResolvedResourceUse>& uses) const
{
    const VkPhysicalDevice physicalDevice = m_services.device->GetPhysicalDevice();
    for (const ResolvedResourceUse& use : uses)
    {
        if (use.kind != ResourceKind::IMAGE) continue;
        if (use.usage != ResourceUsage::COLOR_ATTACHMENT && use.usage != ResourceUsage::DEPTH_STENCIL_ATTACHMENT &&
            use.usage != ResourceUsage::PRESENT)
        {
            continue;
        }
        // A graph-owned declaration was already queried at Build with the full usage it is created with
        // (`ValidateImageDeclarationSampleSupport`); only an imported attachment can change after Build.
        if (!IsImportedResource(use.handle)) continue;
        const VkImageUsageFlags roleUsage = use.usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT
                                                ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                                : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ValidateImageSampleSupport("Node '" + nodeName + "' attachment '" + use.handle + "': ", physicalDevice,
                                   ResolveImageFormat(use.handle), roleUsage, ResolveImageSampleCount(use.handle));
    }
}

void RenderGraphBuilder::Impl::ValidateNodeResolveAttachments(const std::string& nodeName,
                                                              const std::vector<ResolvedResourceUse>& uses,
                                                              const std::vector<ResolveAttachment>& resolveAttachments,
                                                              bool bCheckDeviceSupport) const
{
    const VkPhysicalDevice physicalDevice = m_services.device->GetPhysicalDevice();
    const VkPhysicalDeviceDepthStencilResolveProperties& properties =
        m_services.device->GetDepthStencilResolveProperties();
    const ResolveModeCapabilities capabilities{
        .supportedDepthModes = properties.supportedDepthResolveModes,
        .supportedStencilModes = properties.supportedStencilResolveModes,
        .independentResolveNone = properties.independentResolveNone == VK_TRUE,
        .independentResolve = properties.independentResolve == VK_TRUE,
    };
    const auto findSource = [&uses](const ResourceHandle& handle) -> const ResolvedResourceUse*
    {
        for (const ResolvedResourceUse& use : uses)
        {
            if (use.handle != handle) continue;
            if (use.usage == ResourceUsage::COLOR_ATTACHMENT || use.usage == ResourceUsage::PRESENT ||
                use.usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT)
            {
                return &use;
            }
        }
        return nullptr;
    };
    const auto findTarget = [&uses](const ResourceHandle& handle) -> const ResolvedResourceUse*
    {
        for (const ResolvedResourceUse& use : uses)
        {
            if (use.handle == handle && use.usage == ResourceUsage::RESOLVE_ATTACHMENT) return &use;
        }
        return nullptr;
    };

    for (const ResolvedResourceUse& use : uses)
    {
        if (use.usage != ResourceUsage::RESOLVE_ATTACHMENT) continue;
        const bool bPaired = std::any_of(resolveAttachments.begin(), resolveAttachments.end(),
                                         [&use](const ResolveAttachment& entry) { return entry.target == use.handle; });
        if (!bPaired)
        {
            throw std::runtime_error(
                "Node '" + nodeName + "' declares a RESOLVE_ATTACHMENT use of '" + use.handle +
                "' without a resolveAttachments entry naming it as a target; every RESOLVE_ATTACHMENT use must "
                "name its multisampled source in RenderGraphNodeCreateInfo::resolveAttachments.");
        }
    }

    for (const ResolveAttachment& entry : resolveAttachments)
    {
        const ResolvedResourceUse* pSource = findSource(entry.source);
        if (pSource == nullptr)
        {
            throw std::runtime_error("Node '" + nodeName + "' resolves source '" + entry.source +
                                     "', but the node has no COLOR_ATTACHMENT, PRESENT or "
                                     "DEPTH_STENCIL_ATTACHMENT use of that image.");
        }
        const ResolvedResourceUse* pTarget = findTarget(entry.target);
        if (pTarget == nullptr)
        {
            throw std::runtime_error("Node '" + nodeName + "' resolves target '" + entry.target +
                                     "', but the node has no RESOLVE_ATTACHMENT use of that image; declare it with "
                                     "io = WRITE, usage = RESOLVE_ATTACHMENT, kind = IMAGE.");
        }

        const bool bDepthStencil = pSource->usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT;
        const VkFormat sourceFormat = ResolveImageFormat(entry.source);
        const VkFormat targetFormat = ResolveImageFormat(entry.target);
        bool bTargetUsageKnown = false;
        VkImageUsageFlags targetUsage = 0;
        if (IsImportedResource(entry.target))
        {
            // An import wins over a declaration of the same handle; its usage bits are the host's promise.
        }
        else if (const std::optional<ResourceDesc> desc = GetResourceDesc(entry.target); desc.has_value())
        {
            if (const auto* pImageDesc = std::get_if<ImageResourceDesc>(&*desc))
            {
                bTargetUsageKnown = true;
                targetUsage = pImageDesc->usage;
            }
        }

        ResolveAttachmentFacts facts;
        facts.attachment = entry;
        facts.bSourceDepthStencil = bDepthStencil;
        facts.bSourceHasStencilAspect = HasStencilAspect(sourceFormat);
        facts.sourceFormat = sourceFormat;
        facts.targetFormat = targetFormat;
        facts.sourceSampleCount = ResolveImageSampleCount(entry.source);
        facts.targetSampleCount = ResolveImageSampleCount(entry.target);
        facts.sourceExtent = EffectiveAttachmentExtent(*pSource, ResolveImageExtent(entry.source));
        facts.targetExtent = EffectiveAttachmentExtent(*pTarget, ResolveImageExtent(entry.target));
        facts.bTargetUsageKnown = bTargetUsageKnown;
        facts.bTargetHasColorAttachmentUsage = (targetUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0;
        facts.bTargetHasDepthStencilAttachmentUsage = (targetUsage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
        ValidateResolveAttachment(nodeName, facts, capabilities);

        if (!bCheckDeviceSupport) continue;
        const VkImageUsageFlags sourceUsage =
            bDepthStencil ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        // Graph-owned images were queried at Build with their full create usage; imported images are the ones
        // whose format/sample count can change after Build.
        if (IsImportedResource(entry.source))
        {
            ValidateImageSampleSupport("Node '" + nodeName + "' resolve source '" + entry.source + "': ",
                                       physicalDevice, sourceFormat, sourceUsage, facts.sourceSampleCount);
        }
        if (IsImportedResource(entry.target))
        {
            ValidateImageSampleSupport("Node '" + nodeName + "' resolve target '" + entry.target + "': ",
                                       physicalDevice, targetFormat, sourceUsage, facts.targetSampleCount);
        }
    }
}

void RenderGraphBuilder::Impl::ValidateImageDeclarationSampleSupport() const
{
    const VkPhysicalDevice physicalDevice = m_services.device->GetPhysicalDevice();
    for (const auto& [handle, desc] : m_resourceDescRegistry)
    {
        if (m_importedResources.find(handle) != m_importedResources.end()) continue;
        const auto* pImageDesc = std::get_if<ImageResourceDesc>(&desc);
        if (pImageDesc == nullptr) continue;
        const VkImageCreateInfo imageInfo = MakeImageCreateInfo(physicalDevice, *pImageDesc);
        VkImageUsageFlags usage = imageInfo.usage;
        // The persistent path adds SAMPLED_BIT in `AllocateResource`; a transient image is created with the
        // declaration's effective usage only. Query the usage the image is actually created with.
        if (!IsAliasedTransient(desc)) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        ValidateImageSampleSupport("Graph-owned image '" + handle + "': ", physicalDevice, pImageDesc->format, usage,
                                   pImageDesc->sampleCount);
    }
}

VkImageView RenderGraphBuilder::Impl::ResolveAttachmentView(const std::string& nodeName, const ResolvedResourceUse& use,
                                                            const IGraphImage& image)
{
    const uint32_t nMips = image.GetImageMipCount();
    const uint32_t nLayers = image.GetImageLayerCount();
    const ImageSubresourceRange effective = ResolveEffectiveImageRange(use, nMips, nLayers);
    if (IsWholeImageSubresourceRange(effective, nMips, nLayers))
    {
        return image.getView();
    }
    if (IsImportedResource(use.handle))
    {
        throw std::runtime_error(
            "Node '" + nodeName + "' attaches imported image '" + use.handle +
            "' with a partial imageRange, but the graph does not create per-subresource views on caller-owned "
            "images (#404 follow-up).");
    }

    const VkImageViewCreateInfo viewInfo = ResolveImageUseViewCreateInfo(use, image);
    const AttachmentViewKey key{.image = viewInfo.image,
                                .viewType = viewInfo.viewType,
                                .format = viewInfo.format,
                                .flags = viewInfo.flags,
                                .components = viewInfo.components,
                                .aspectMask = viewInfo.subresourceRange.aspectMask,
                                .baseMipLevel = viewInfo.subresourceRange.baseMipLevel,
                                .levelCount = viewInfo.subresourceRange.levelCount,
                                .baseArrayLayer = viewInfo.subresourceRange.baseArrayLayer,
                                .layerCount = viewInfo.subresourceRange.layerCount};
    if (const auto it = m_attachmentViews.find(key); it != m_attachmentViews.end()) return it->second;

    const VkImageView view = m_services.resourceAllocator->CreateImageView(viewInfo);
    m_attachmentViews.emplace(key, view);
    return view;
}

void RenderGraphBuilder::Impl::DestroyAttachmentViewsForImage(VkImage image)
{
    for (auto it = m_attachmentViews.begin(); it != m_attachmentViews.end();)
    {
        if (it->first.image != image)
        {
            ++it;
            continue;
        }
        if (it->second != VK_NULL_HANDLE) m_services.resourceAllocator->DestroyImageView(it->second);
        it = m_attachmentViews.erase(it);
    }
}

void RenderGraphBuilder::Impl::DestroyAllAttachmentViews()
{
    for (const auto& [key, view] : m_attachmentViews)
    {
        if (view != VK_NULL_HANDLE) m_services.resourceAllocator->DestroyImageView(view);
    }
    m_attachmentViews.clear();
}

void RenderGraphBuilder::Impl::ValidateNodeAccelerationStructures(const std::string& nodeName,
                                                                  const std::vector<ResolvedResourceUse>& uses) const
{
    for (const ResolvedResourceUse& use : uses)
    {
        if (use.kind != ResourceKind::ACCELERATION_STRUCTURE && use.usage != ResourceUsage::ACCEL_STRUCTURE) continue;
        const std::string sPrefix = "Node '" + nodeName + "' uses acceleration structure '" + use.handle + "', but ";
        const IGraphResource* pResource = ResolveResource(use.handle);
        if (pResource == nullptr)
        {
            throw std::runtime_error(sPrefix + "the resource does not resolve; import it before Build.");
        }
        if (pResource->GetResourceKind() != ResourceKind::ACCELERATION_STRUCTURE)
        {
            throw std::runtime_error(sPrefix + "the resource is not an acceleration structure.");
        }
        const auto* pAccelerationStructure = static_cast<const IGraphAccelerationStructure*>(pResource);
        ValidateAccelerationStructureContract(sPrefix, *pAccelerationStructure);
        const auto imported = m_importedAccelerationStructureIdentities.find(use.handle);
        if (imported != m_importedAccelerationStructureIdentities.end() &&
            (imported->second.handle != pAccelerationStructure->GetAccelerationStructure() ||
             imported->second.address != pAccelerationStructure->GetDeviceAddress() ||
             imported->second.backingBuffer != pAccelerationStructure->GetBackingBuffer() ||
             imported->second.backingUsage != pAccelerationStructure->GetBackingBufferUsage()))
        {
            throw std::runtime_error(
                sPrefix +
                "it changed since it was imported; an in-place refit keeps the handle, device address and "
                "backing buffer, while a recreated structure must be re-imported with ImportResource so the "
                "graph's root data and barriers track the new structure.");
        }
    }
}

std::vector<RenderGraphBuilder::Impl::AccelerationStructureExecutionUse>
RenderGraphBuilder::Impl::CollectAccelerationStructureUses(const std::vector<CompiledRenderGraphNode>& nodes) const
{
    std::vector<AccelerationStructureExecutionUse> uses;
    for (const CompiledRenderGraphNode& node : nodes)
    {
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            if (use.kind != ResourceKind::ACCELERATION_STRUCTURE && use.usage != ResourceUsage::ACCEL_STRUCTURE)
            {
                continue;
            }
            if (!IsImportedResource(use.handle)) continue;
            const IGraphResource* pResource = ResolveResource(use.handle);
            if (pResource == nullptr || pResource->GetResourceKind() != ResourceKind::ACCELERATION_STRUCTURE)
            {
                continue;
            }
            const auto* pAccelerationStructure = static_cast<const IGraphAccelerationStructure*>(pResource);
            AccelerationStructureExecutionUse entry;
            entry.name = use.handle;
            entry.handle = pAccelerationStructure->GetAccelerationStructure();
            entry.address = pAccelerationStructure->GetDeviceAddress();
            entry.bWritten = use.io == ResourceIOType::WRITE;
            entry.nodeName = node.name;
            uses.push_back(std::move(entry));
        }
    }
    return uses;
}

void RenderGraphBuilder::Impl::ValidateAccelerationStructureInFlightUses(
    uint32_t currentSlot, const std::vector<AccelerationStructureExecutionUse>& currentUses) const
{
    if (currentUses.empty() || currentSlot >= m_inFlightAccelerationStructureUses.size()) return;
    for (uint32_t slot = 0; slot < m_inFlightAccelerationStructureUses.size(); ++slot)
    {
        if (slot == currentSlot || m_executor.IsSlotComplete(slot)) continue;
        for (const AccelerationStructureExecutionUse& current : currentUses)
        {
            for (const AccelerationStructureExecutionUse& prior : m_inFlightAccelerationStructureUses[slot])
            {
                if (current.handle != prior.handle || current.address != prior.address) continue;
                if (!current.bWritten && !prior.bWritten) continue;
                const char* sCurrentRole = current.bWritten ? "writes" : "reads";
                const char* sPriorRole = prior.bWritten ? "writes" : "reads";
                throw std::runtime_error(
                    "Node '" + current.nodeName + "' " + sCurrentRole + " imported acceleration structure '" +
                    current.name + "' while in-flight execution in slot " + std::to_string(slot) +
                    " is still using the same structure (node '" + prior.nodeName + "' " + sPriorRole +
                    " it). The graph records barriers per execution and does not order one execution against "
                    "another, so rebuilding or overwriting a structure an in-flight execution uses is a data "
                    "race. Double-buffer the structure with two imports (one per in-flight execution) or "
                    "construct the builder with inFlightCount = 1.");
            }
        }
    }
}

void RenderGraphBuilder::Impl::RecordAccelerationStructureInFlightUses(
    uint32_t slot, std::vector<AccelerationStructureExecutionUse> uses)
{
    if (slot >= m_inFlightAccelerationStructureUses.size()) return;
    m_inFlightAccelerationStructureUses[slot] = std::move(uses);
}

/// Check a node's shader/execute shape against its queue type (#132), and reject shader names on the
/// queue types that create no pipeline (#375).
///
/// A wrong count here compiles a pipeline with a stage missing, which fails much later at draw with a
/// descriptor or push-constant mismatch far from the cause. A `CPU` or `COPY` node creates no pipeline, so
/// shader names on it would be ignored by `Execute`; before #375 they also acquired static heap descriptors
/// nothing read.
void ValidateNodeShape(const RenderGraphNodeCreateInfo& nodeCreateInfo)
{
    const std::string& nodeName = nodeCreateInfo.nodeName;
    if (nodeCreateInfo.queueType != QueueType::CPU && !nodeCreateInfo.execute)
    {
        throw std::runtime_error("Node '" + nodeName +
                                 "' is a GPU node with no execute callback, so it would record nothing.");
    }
    switch (nodeCreateInfo.queueType)
    {
        case QueueType::GRAPHICS:
            if (!nodeCreateInfo.rtShaderNames.empty())
            {
                throw std::runtime_error("Graphics node '" + nodeName + "' declares " +
                                         std::to_string(nodeCreateInfo.rtShaderNames.size()) +
                                         " ray tracing shader(s); rtShaderNames is only for RAY_TRACING nodes.");
            }
            // A node with no shader is a no-op used for mapping or dependency tests; a graphics pipeline
            // takes two (vertex + fragment or mesh + fragment) or three (task + mesh + fragment) modules.
            // The exact stage set is derived from reflection at AddNode, not from the count.
            if (!nodeCreateInfo.shaderNames.empty() && nodeCreateInfo.shaderNames.size() != 2 &&
                nodeCreateInfo.shaderNames.size() != 3)
            {
                throw std::runtime_error(
                    "Graphics node '" + nodeName + "' declares " + std::to_string(nodeCreateInfo.shaderNames.size()) +
                    " shader(s); a graphics pipeline takes 2 shaders (vertex + fragment, or mesh + fragment) or 3 "
                    "(task + mesh + fragment).");
            }
            break;
        case QueueType::COMPUTE:
            if (!nodeCreateInfo.rtShaderNames.empty())
            {
                throw std::runtime_error("Compute node '" + nodeName + "' declares " +
                                         std::to_string(nodeCreateInfo.rtShaderNames.size()) +
                                         " ray tracing shader(s); rtShaderNames is only for RAY_TRACING nodes.");
            }
            if (!nodeCreateInfo.shaderNames.empty() && nodeCreateInfo.shaderNames.size() != 1)
            {
                throw std::runtime_error("Compute node '" + nodeName + "' declares " +
                                         std::to_string(nodeCreateInfo.shaderNames.size()) +
                                         " shader(s); a compute pipeline takes exactly one.");
            }
            break;
        case QueueType::COPY:
        case QueueType::CPU:
        {
            const size_t nShaderCount = nodeCreateInfo.shaderNames.size() + nodeCreateInfo.rtShaderNames.size();
            if (nShaderCount != 0)
            {
                const char* sQueue = nodeCreateInfo.queueType == QueueType::CPU ? "CPU" : "COPY";
                throw std::runtime_error(std::string(sQueue) + " node '" + nodeName + "' declares " +
                                         std::to_string(nShaderCount) + " shader(s); a " + sQueue +
                                         " node creates no pipeline, so shaderNames and rtShaderNames must be empty.");
            }
            break;
        }
        case QueueType::RAY_TRACING:
            if (!nodeCreateInfo.shaderNames.empty())
            {
                throw std::runtime_error("Ray tracing node '" + nodeName + "' declares " +
                                         std::to_string(nodeCreateInfo.shaderNames.size()) +
                                         " shader(s) in shaderNames; use rtShaderNames for ray tracing stages.");
            }
            break;
        case QueueType::COUNT:
            break;
    }

    size_t depthAttachmentCount = 0;
    for (const ResourceUse& use : nodeCreateInfo.resourceUses)
    {
        if (use.usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT) ++depthAttachmentCount;
    }
    if (depthAttachmentCount > 1)
    {
        throw std::runtime_error("Node '" + nodeName + "' declares " + std::to_string(depthAttachmentCount) +
                                 " DEPTH_STENCIL_ATTACHMENT uses; a node renders to at most one depth/stencil "
                                 "attachment.");
    }
    if (nodeCreateInfo.depthStencilClearValue.has_value())
    {
        if (depthAttachmentCount == 0)
        {
            throw std::runtime_error("Node '" + nodeName +
                                     "' declares depthStencilClearValue, but it has no DEPTH_STENCIL_ATTACHMENT use "
                                     "to clear.");
        }
        const VkClearDepthStencilValue& clear = *nodeCreateInfo.depthStencilClearValue;
        if (!std::isfinite(clear.depth) || clear.depth < 0.0F || clear.depth > 1.0F)
        {
            throw std::runtime_error("Node '" + nodeName +
                                     "' sets depthStencilClearValue.depth = " + std::to_string(clear.depth) +
                                     ", which must be finite and in [0, 1] (the graph does not enable "
                                     "VK_EXT_depth_range_unrestricted).");
        }
        if (clear.stencil > 255)
        {
            throw std::runtime_error("Node '" + nodeName +
                                     "' sets depthStencilClearValue.stencil = " + std::to_string(clear.stencil) +
                                     ", which is above 255 (the stencil aspect has at most 8 bits).");
        }
    }

    // Resolve declarations are paired here, before resources are resolved or any device is touched, so a
    // malformed pairing fails at the line that declared it. Compatibility (sample counts, format, extent,
    // supported modes and target usage) is checked at Build/Execute where the resources and the device are
    // known.
    if (!nodeCreateInfo.resolveAttachments.empty() && nodeCreateInfo.queueType != QueueType::GRAPHICS)
    {
        throw std::runtime_error("Node '" + nodeName +
                                 "' declares resolveAttachments, but only GRAPHICS nodes record a dynamic-rendering "
                                 "instance; a resolve belongs to the pass that renders the multisampled target.");
    }
    const auto isValidResolveMode = [](ResolveMode mode)
    {
        switch (mode)
        {
            case ResolveMode::NONE:
            case ResolveMode::SAMPLE_ZERO:
            case ResolveMode::AVERAGE:
            case ResolveMode::MIN:
            case ResolveMode::MAX:
                return true;
            case ResolveMode::COUNT:
                return false;
        }
        return false;
    };
    const auto isRenderedAttachmentUsage = [](ResourceUsage usage)
    {
        return usage == ResourceUsage::COLOR_ATTACHMENT || usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT ||
               usage == ResourceUsage::PRESENT;
    };
    std::unordered_set<ResourceHandle> resolveSources;
    std::unordered_set<ResourceHandle> resolveTargets;
    for (const ResolveAttachment& entry : nodeCreateInfo.resolveAttachments)
    {
        if (!isValidResolveMode(entry.mode) || !isValidResolveMode(entry.stencilMode))
        {
            throw std::runtime_error("Node '" + nodeName +
                                     "' declares resolveAttachments with an invalid ResolveMode value (mode " +
                                     std::to_string(static_cast<uint32_t>(entry.mode)) + ", stencilMode " +
                                     std::to_string(static_cast<uint32_t>(entry.stencilMode)) +
                                     "); use NONE, SAMPLE_ZERO, AVERAGE, MIN or MAX.");
        }
        if (entry.source == entry.target)
        {
            throw std::runtime_error("Node '" + nodeName + "' declares resolveAttachments with '" + entry.source +
                                     "' as both source and target; a resolve needs two distinct images.");
        }
        if (!resolveSources.insert(entry.source).second)
        {
            throw std::runtime_error("Node '" + nodeName +
                                     "' declares more than one resolveAttachments entry with "
                                     "source '" +
                                     entry.source +
                                     "'; one multisampled attachment resolves into one "
                                     "target.");
        }
        if (!resolveTargets.insert(entry.target).second)
        {
            throw std::runtime_error("Node '" + nodeName +
                                     "' declares more than one resolveAttachments entry with "
                                     "target '" +
                                     entry.target + "'; one single-sampled target receives one resolve.");
        }

        const ResourceUse* pSourceUse = nullptr;
        size_t nSourceUses = 0;
        size_t nTargetResolveUses = 0;
        for (const ResourceUse& use : nodeCreateInfo.resourceUses)
        {
            if (use.handle == entry.source && isRenderedAttachmentUsage(use.usage))
            {
                pSourceUse = &use;
                ++nSourceUses;
            }
            if (use.handle == entry.target && use.usage == ResourceUsage::RESOLVE_ATTACHMENT)
            {
                ++nTargetResolveUses;
                if (use.io != ResourceIOType::WRITE || use.kind != ResourceKind::IMAGE)
                {
                    throw std::runtime_error("Node '" + nodeName + "' declares resolveAttachments target '" +
                                             entry.target + "' with a RESOLVE_ATTACHMENT use that is " +
                                             NameOf(use.io) + " of " + NameOfKind(use.kind) +
                                             "; a resolve target use must be WRITE and an image.");
                }
            }
        }
        if (nSourceUses == 0)
        {
            throw std::runtime_error("Node '" + nodeName + "' declares resolveAttachments source '" + entry.source +
                                     "', but the node has no COLOR_ATTACHMENT, PRESENT or DEPTH_STENCIL_ATTACHMENT use "
                                     "of that image; the source is the multisampled attachment being resolved.");
        }
        if (nSourceUses > 1)
        {
            throw std::runtime_error("Node '" + nodeName + "' declares resolveAttachments source '" + entry.source +
                                     "', which matches " + std::to_string(nSourceUses) +
                                     " rendered attachment uses on this node; declare the source image once.");
        }
        if (nTargetResolveUses == 0)
        {
            throw std::runtime_error("Node '" + nodeName + "' declares resolveAttachments target '" + entry.target +
                                     "', but the node has no RESOLVE_ATTACHMENT use of that image; declare it with io "
                                     "= WRITE, usage = RESOLVE_ATTACHMENT, kind = IMAGE.");
        }
        if (nTargetResolveUses > 1)
        {
            throw std::runtime_error("Node '" + nodeName + "' declares resolveAttachments target '" + entry.target +
                                     "', which matches " + std::to_string(nTargetResolveUses) +
                                     " RESOLVE_ATTACHMENT uses on this node; declare the target image once.");
        }
        for (const ResourceUse& use : nodeCreateInfo.resourceUses)
        {
            if (use.handle == entry.target && isRenderedAttachmentUsage(use.usage))
            {
                throw std::runtime_error("Node '" + nodeName + "' uses resolve target '" + entry.target + "' as " +
                                         NameOf(use.usage) +
                                         " as well; a resolve target cannot also be a rendered attachment of the same "
                                         "node.");
            }
        }

        if (pSourceUse->usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT)
        {
            if (entry.mode == ResolveMode::NONE && entry.stencilMode == ResolveMode::NONE)
            {
                throw std::runtime_error("Node '" + nodeName + "' resolves depth/stencil attachment '" + entry.source +
                                         "' with both mode and stencilMode NONE; set at least one resolve mode.");
            }
        }
        else
        {
            if (entry.mode != ResolveMode::SAMPLE_ZERO && entry.mode != ResolveMode::AVERAGE)
            {
                throw std::runtime_error(
                    "Node '" + nodeName + "' resolves colour attachment '" + entry.source + "' with mode " +
                    NameOf(entry.mode) +
                    "; a colour resolve uses SAMPLE_ZERO for an integer format or AVERAGE for a non-integer format "
                    "(VUID-VkRenderingAttachmentInfo-imageView-06129 and -06130).");
            }
            if (entry.stencilMode != ResolveMode::NONE)
            {
                throw std::runtime_error("Node '" + nodeName + "' resolves colour attachment '" + entry.source +
                                         "' with stencilMode " + NameOf(entry.stencilMode) +
                                         "; a colour attachment has no stencil aspect to resolve.");
            }
        }
    }
    for (const ResourceUse& use : nodeCreateInfo.resourceUses)
    {
        if (use.usage != ResourceUsage::RESOLVE_ATTACHMENT) continue;
        if (resolveTargets.find(use.handle) != resolveTargets.end()) continue;
        throw std::runtime_error(
            "Node '" + nodeName + "' declares a RESOLVE_ATTACHMENT use of '" + use.handle +
            "' without a resolveAttachments entry naming it as a target; every RESOLVE_ATTACHMENT use must pair "
            "with its multisampled source in RenderGraphNodeCreateInfo::resolveAttachments.");
    }
}

/// Check that an image role fits the image's format (#143).
///
/// Extents are checked separately; this is the format half. A depth role on a colour format (and the
/// reverse) is a declaration error the driver would otherwise report, and a storage image on a format the
/// device cannot store to is the same class.
/// @param nodeName       Node declaring the use, for the message.
/// @param use            The use.
/// @param physicalDevice Device whose format support decides the storage check.
void ValidateImageRoleFormat(const std::string& nodeName, const ResolvedResourceUse& use,
                             VkPhysicalDevice physicalDevice)
{
    if (use.kind != ResourceKind::IMAGE) return;

    const bool bDepthFormat = IsDepthStencilFormat(use.format);
    const std::string sFormat = std::to_string(static_cast<int>(use.format));
    switch (use.usage)
    {
        case ResourceUsage::DEPTH_STENCIL_ATTACHMENT:
            if (!bDepthFormat)
            {
                throw std::runtime_error("Node '" + nodeName + "' uses image '" + use.handle +
                                         "' as a depth/stencil attachment, but format " + sFormat +
                                         " is a colour format.");
            }
            break;
        case ResourceUsage::COLOR_ATTACHMENT:
            if (bDepthFormat)
            {
                throw std::runtime_error("Node '" + nodeName + "' uses image '" + use.handle +
                                         "' as a colour attachment, but format " + sFormat + " is a depth format.");
            }
            break;
        case ResourceUsage::RESOLVE_ATTACHMENT:
            // The paired source decides whether the target is a colour or a depth/stencil resolve target;
            // `ValidateNodeResolveAttachments` checks the format, sample count and usage against it at
            // Build and Execute, where the pairing is known.
            break;
        case ResourceUsage::STORAGE_IMAGE:
        {
            VkFormatProperties formatProperties{};
            vkGetPhysicalDeviceFormatProperties(physicalDevice, use.format, &formatProperties);
            if ((formatProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0)
            {
                throw std::runtime_error("Node '" + nodeName + "' uses image '" + use.handle +
                                         "' as a storage image, but format " + sFormat +
                                         " has no storage support on this device.");
            }
            break;
        }
        default:
            break;
    }
}

void RenderGraphBuilder::Impl::AddNode(const RenderGraphNodeCreateInfo& nodeCreateInfo)
{
    const std::string& nodeName = nodeCreateInfo.nodeName;

    if (m_renderGraphNodes.find(nodeName) != m_renderGraphNodes.end())
    {
        throw std::runtime_error("Node with name '" + nodeCreateInfo.nodeName +
                                 "' already exists in the render graph.");
    }

    ValidateNodeShape(nodeCreateInfo);

    // `async` is accepted on every device, but only a dedicated compute family makes it concurrent. On a
    // single family the node still gets its own compute segment, on the graphics family, so the timeline
    // serialises it. Warn once per process - a frame loop rebuilds every frame, so per-build would be
    // noise - and let an author choose from the same query this message names.
    if (nodeCreateInfo.async && !m_services.device->IsComputeQueueDedicated())
    {
        static std::once_flag s_asyncDegradedWarning;
        std::call_once(s_asyncDegradedWarning,
                       [&nodeName, this]
                       {
                           std::cerr << "[WARNING]: node '" << nodeName
                                     << "' asks for async compute, but this device has no dedicated compute "
                                        "family (graphics family "
                                     << m_services.device->GetGraphicsQueueFamily()
                                     << " is also the compute family). The node still gets its own compute "
                                        "segment, but on that family, so it is serialised rather than "
                                        "concurrent. Query RenderDevice::IsComputeQueueDedicated() to choose "
                                        "async per device."
                                     << std::endl;
                       });
    }

    m_renderGraphNodes[nodeName] = {.name = nodeName};
    m_dependencyGraph.AddNode(nodeName);

    auto& rgn = m_renderGraphNodes.at(nodeName);
    rgn.queueType = nodeCreateInfo.queueType;
    rgn.async = nodeCreateInfo.async;
    rgn.costHint = nodeCreateInfo.costHint;
    rgn.attachmentClearValues = nodeCreateInfo.attachmentClearValues;
    rgn.depthStencilClearValue = nodeCreateInfo.depthStencilClearValue;
    rgn.resolveAttachments = nodeCreateInfo.resolveAttachments;
    rgn.specializationConstants = nodeCreateInfo.specializationConstants;

    // Load shaders
    if (nodeCreateInfo.shaderNames.size() > static_cast<size_t>(MAX_SHADER_STAGES))
    {
        throw std::runtime_error("Node '" + nodeName + "' declares more shaders than MAX_SHADER_STAGES.");
    }
    // A module whose reflected stage or required feature this device did not enable fails in the validation
    // layer inside vkCreateShaderModule, before AddNode or Build can name the node. Validate the reflection
    // before the module is created, so the graph reports its own error instead of aborting.
    const auto validateShaderReflectionForDevice =
        [this, &nodeName](const ShaderReflection& reflection, const std::string& shaderName)
    {
        for (const ShaderReflection::EntryPoint& entryPoint : reflection.entryPoints)
        {
            if (entryPoint.stage == VK_SHADER_STAGE_MESH_BIT_EXT && !m_services.device->IsMeshShaderEnabled())
            {
                throw std::runtime_error("Node '" + nodeName + "': shader '" + shaderName +
                                         "' declares the mesh shader stage (entry point '" + entryPoint.name +
                                         "'), which requires the VK_EXT_mesh_shader meshShader feature; this device "
                                         "did not enable it.");
            }
            if (entryPoint.stage == VK_SHADER_STAGE_TASK_BIT_EXT && !m_services.device->IsTaskShaderEnabled())
            {
                throw std::runtime_error("Node '" + nodeName + "': shader '" + shaderName +
                                         "' declares the task shader stage (entry point '" + entryPoint.name +
                                         "'), which requires the VK_EXT_mesh_shader taskShader feature; this device "
                                         "did not enable it.");
            }
            const bool bRayTracingStage = entryPoint.stage == VK_SHADER_STAGE_RAYGEN_BIT_KHR ||
                                          entryPoint.stage == VK_SHADER_STAGE_MISS_BIT_KHR ||
                                          entryPoint.stage == VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR ||
                                          entryPoint.stage == VK_SHADER_STAGE_ANY_HIT_BIT_KHR ||
                                          entryPoint.stage == VK_SHADER_STAGE_INTERSECTION_BIT_KHR ||
                                          entryPoint.stage == VK_SHADER_STAGE_CALLABLE_BIT_KHR;
            if (bRayTracingStage && !m_services.device->IsRayTracingPipelineEnabled())
            {
                throw std::runtime_error(
                    "Node '" + nodeName + "': shader '" + shaderName +
                    "' declares a ray-tracing shader stage (entry point '" + entryPoint.name +
                    "'), which requires the VK_KHR_ray_tracing_pipeline rayTracingPipeline feature; this device did "
                    "not enable it.");
            }
        }
        for (const std::string& sFeature : reflection.requiredFeatures)
        {
            const std::optional<FeatureTier> tier = FindFeatureTier(sFeature);
            if (!tier.has_value()) continue;
            if (m_services.device->GetFeatureTierStatus(*tier).bEnabled) continue;
            std::string sDetail = sFeature;
            if (*tier == FeatureTier::RayQuery)
            {
                sDetail += " (" + std::string(VK_KHR_RAY_QUERY_EXTENSION_NAME) + ")";
            }
            else if (*tier == FeatureTier::RayTracingPipeline)
            {
                sDetail += " (" + std::string(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) + ")";
            }
            else if (*tier == FeatureTier::MeshShader)
            {
                sDetail += " (" + std::string(VK_EXT_MESH_SHADER_EXTENSION_NAME) + ")";
            }
            throw std::runtime_error("Node '" + nodeName + "': shader '" + shaderName +
                                     "' requires the Vulkan feature '" + sDetail +
                                     "', which this device did not enable; enable it at device creation or use a "
                                     "different shader.");
        }
        // A shader that declares an acceleration-structure type gets its TLAS from root data, so the
        // acceleration-structure tier must be enabled even when no resource use has been resolved yet.
        if (reflection.bUsesAccelerationStructure && !m_services.device->IsAccelerationStructureEnabled())
        {
            throw std::runtime_error(
                "Node '" + nodeName + "': shader '" + shaderName +
                "' uses an acceleration structure (OpTypeAccelerationStructureKHR), which requires "
                "VK_KHR_acceleration_structure with accelerationStructure; this device did not enable it.");
        }
    };
    const auto shaderStageValidator = [validateShaderReflectionForDevice](std::string shaderName)
    {
        return
            [validateShaderReflectionForDevice, shaderName = std::move(shaderName)](const ShaderReflection& reflection)
        { validateShaderReflectionForDevice(reflection, shaderName); };
    };
    int shaderIdx = 0;
    for (const auto& shaderName : nodeCreateInfo.shaderNames)
    {
        auto key = LoadShaderAsset(shaderName, shaderStageValidator(shaderName));
        if (!key)
        {
            // Skipping the stage here produced a pipeline compiled without it, which failed much later
            // at draw time with a descriptor or push-constant mismatch far from the cause. A shader the
            // node asked for and the build did not produce is a hard error.
            throw std::runtime_error("Node '" + nodeName + "' declares shader '" + shaderName +
                                     "', which could not be loaded.");
        }
        rgn.shaders[shaderIdx++] = key.value();
    }

    // Load ray tracing shaders (raygen / miss / closest hit).
    if (nodeCreateInfo.rtShaderNames.size() > rgn.rtShaders.size())
    {
        throw std::runtime_error("Node '" + nodeName + "' declares more ray tracing shaders than the " +
                                 std::to_string(rgn.rtShaders.size()) + " supported (raygen / miss / closest hit).");
    }
    for (size_t i = 0; i < nodeCreateInfo.rtShaderNames.size(); ++i)
    {
        const std::string& shaderName = nodeCreateInfo.rtShaderNames[i];
        auto key = LoadShaderAsset(shaderName, shaderStageValidator(shaderName));
        if (!key)
        {
            throw std::runtime_error("Ray tracing node '" + nodeName + "' declares shader '" +
                                     nodeCreateInfo.rtShaderNames[i] + "', which could not be loaded.");
        }
        rgn.rtShaders[i] = key.value();
    }

    // A cache hit returns before the validator ran, so a module another caller loaded without validating it
    // could still require a feature this device did not enable. Check the loaded reflections again; the
    // validation is cheap (a stage scan and a short feature list) and keeps the named error guaranteed.
    for (size_t i = 0; i < nodeCreateInfo.shaderNames.size() && i < rgn.shaders.size(); ++i)
    {
        if (const ShaderAsset* pAsset = ResolveShaderAsset(rgn.shaders[i]))
        {
            validateShaderReflectionForDevice(pAsset->shaderReflection, nodeCreateInfo.shaderNames[i]);
        }
    }
    for (size_t i = 0; i < nodeCreateInfo.rtShaderNames.size() && i < rgn.rtShaders.size(); ++i)
    {
        if (const ShaderAsset* pAsset = ResolveShaderAsset(rgn.rtShaders[i]))
        {
            validateShaderReflectionForDevice(pAsset->shaderReflection, nodeCreateInfo.rtShaderNames[i]);
        }
    }

    // M5 (#399): a shader that declares an acceleration-structure type reads it through a root-data device
    // address, so the node must declare an ACCEL_STRUCTURE READ use. That use emits the build-to-read
    // barrier and keeps the structure alive, and GetAccelerationStructureAddress checks it; without it the
    // shader could trace an unbuilt or stale structure and report zero hits.
    {
        std::string sAsUser;
        const auto recordFirstAsUser = [&sAsUser](const ShaderAsset* pAsset, const std::string& shaderName)
        {
            if (sAsUser.empty() && pAsset != nullptr && pAsset->shaderReflection.bUsesAccelerationStructure)
            {
                sAsUser = shaderName;
            }
        };
        for (size_t i = 0; i < nodeCreateInfo.shaderNames.size() && i < rgn.shaders.size(); ++i)
        {
            recordFirstAsUser(ResolveShaderAsset(rgn.shaders[i]), nodeCreateInfo.shaderNames[i]);
        }
        for (size_t i = 0; i < nodeCreateInfo.rtShaderNames.size() && i < rgn.rtShaders.size(); ++i)
        {
            recordFirstAsUser(ResolveShaderAsset(rgn.rtShaders[i]), nodeCreateInfo.rtShaderNames[i]);
        }
        if (!sAsUser.empty())
        {
            const bool bHasAccelerationStructureRead = std::any_of(
                nodeCreateInfo.resourceUses.begin(), nodeCreateInfo.resourceUses.end(), [](const ResourceUse& use)
                { return use.usage == ResourceUsage::ACCEL_STRUCTURE && use.io == ResourceIOType::READ; });
            if (!bHasAccelerationStructureRead)
            {
                throw std::runtime_error(
                    "Node '" + nodeName + "': shader '" + sAsUser +
                    "' uses an acceleration structure (OpTypeAccelerationStructureKHR), but the node declares no "
                    "ACCEL_STRUCTURE READ use; the graph would neither order its build nor keep it alive, and "
                    "GetAccelerationStructureAddress would reject the read. Declare the TLAS as an "
                    "ACCEL_STRUCTURE READ use and read its address with GetAccelerationStructureAddress.");
            }
        }
    }

    // Derive a graphics node's stage layout from the loaded shaders' reflection. The stage each module
    // implements is a property of the SPIR-V rather than its position in `shaderNames`, so this is where
    // the vertex/mesh layout is decided and malformed sets are rejected: duplicate stages, vertex mixed
    // with mesh, a missing fragment, a task stage without a mesh stage, and non-graphics stages.
    if (nodeCreateInfo.queueType == QueueType::GRAPHICS && !nodeCreateInfo.shaderNames.empty())
    {
        std::vector<ShaderReflection> reflections;
        reflections.reserve(nodeCreateInfo.shaderNames.size());
        for (size_t i = 0; i < nodeCreateInfo.shaderNames.size(); ++i)
        {
            const ShaderAsset* shaderAsset = ResolveShaderAsset(rgn.shaders[i]);
            if (shaderAsset == nullptr)
            {
                throw std::runtime_error("Node '" + nodeName + "' declares shader '" + nodeCreateInfo.shaderNames[i] +
                                         "', which could not be loaded.");
            }
            reflections.push_back(shaderAsset->shaderReflection);
        }
        rgn.graphicsStages = DeriveGraphicsShaderStages(reflections, nodeCreateInfo.shaderNames, nodeName);

        std::vector<VkShaderStageFlagBits> stages;
        stages.reserve(rgn.graphicsStages.size());
        for (const DerivedShaderStage& derived : rgn.graphicsStages) stages.push_back(derived.stage);

        // A cache hit returns a module that was created before this call's validator ran, so the derived
        // layout is checked against the device here too. The error names the same feature as the
        // pipeline-state conversion, which a direct caller or a later Build reaches.
        if (IsMeshPipeline(stages))
        {
            if (!m_services.device->IsMeshShaderEnabled())
            {
                throw std::runtime_error("Node '" + nodeName +
                                         "' uses a mesh shader stage, which requires the VK_EXT_mesh_shader meshShader "
                                         "feature; this device did not enable it.");
            }
            if (std::find(stages.begin(), stages.end(), VK_SHADER_STAGE_TASK_BIT_EXT) != stages.end() &&
                !m_services.device->IsTaskShaderEnabled())
            {
                throw std::runtime_error("Node '" + nodeName +
                                         "' uses a task shader stage, which requires the VK_EXT_mesh_shader taskShader "
                                         "feature; this device did not enable it.");
            }
            // A mesh pipeline has no vertex input stage; vertex/index buffer roles would produce barriers for
            // a stage that never runs. Mesh shaders read geometry through a storage buffer or a buffer address.
            for (const ResourceUse& use : nodeCreateInfo.resourceUses)
            {
                if (use.usage != ResourceUsage::VERTEX_BUFFER && use.usage != ResourceUsage::INDEX_BUFFER) continue;
                throw std::runtime_error("Node '" + nodeName + "' is a mesh pipeline and declares resource '" +
                                         use.handle + "' as " + NameOf(use.usage) +
                                         "; a mesh pipeline has no vertex input stage, so mesh shaders read their data "
                                         "through STORAGE_BUFFER (or buffer device addresses).");
            }
        }
    }

    // Resolve resource uses
    const UsageTierPolicy usageTierPolicy{
        .bAccelerationStructureEnabled = m_services.device->IsAccelerationStructureEnabled(),
        .bRayQueryEnabled = m_services.device->IsRayQueryEnabled(),
        .bRayTracingPipelineEnabled = m_services.device->IsRayTracingPipelineEnabled(),
    };
    for (const auto& resourceUse : nodeCreateInfo.resourceUses)
    {
        if (m_resourceDescRegistry.find(resourceUse.handle) == m_resourceDescRegistry.end() &&
            m_importedResources.find(resourceUse.handle) == m_importedResources.end())
        {
            throw std::runtime_error("Node '" + nodeName + "' uses resource '" + resourceUse.handle +
                                     "' which is neither declared with AddResource nor imported.");
        }
        const std::optional<ResourceDesc> resourceDesc = GetResourceDesc(resourceUse.handle);
        const IGraphResource* pImportedResource =
            resourceDesc.has_value() ? nullptr : m_importedResources.at(resourceUse.handle);
        ValidateUseAgainstResource(nodeName, resourceUse, resourceDesc, pImportedResource, nodeCreateInfo.queueType);
        ResolvedResourceUse resolved = ResolveResourceUse(resourceUse, nodeCreateInfo.queueType);
        // Acceleration-structure stages are queue- and tier-aware; reject a declaration this device cannot
        // stage before the node is compiled or recorded.
        ValidateUsageTierPolicy(nodeName, resolved, nodeCreateInfo.queueType, usageTierPolicy);
        // A range on a buffer bound by the heap descriptor is validated at Build(), which knows the
        // descriptor type from the use, so a bad range fails there rather than mid-record in Execute.
        // Fill in allocation-time properties (format / extent) so pipeline + barrier generation can use them.
        if (const auto desc = GetResourceDesc(resourceUse.handle))
        {
            if (const auto* imageDesc = std::get_if<ImageResourceDesc>(&*desc))
            {
                resolved.format = imageDesc->format;
                resolved.extent = {imageDesc->extent.width, imageDesc->extent.height, 1};
                resolved.sampleCount = imageDesc->sampleCount;
            }
        }
        else if (resourceUse.kind == ResourceKind::IMAGE)
        {
            // An imported image has no ResourceDesc, so its format and extent come from the resource
            // itself. Without them the render pass and the render area would be built from zeros.
            const IGraphResource* pResource = ResolveResource(resourceUse.handle);
            if (pResource != nullptr && pResource->GetResourceKind() == ResourceKind::IMAGE)
            {
                const auto* pImage = static_cast<const IGraphImage*>(pResource);
                resolved.format = pImage->GetImageFormat();
                const VkExtent2D extent = pImage->GetImageExtent();
                resolved.extent = {extent.width, extent.height, 1};
                resolved.sampleCount = pImage->GetImageSampleCount();
            }
        }
        rgn.resourceUses.push_back(std::move(resolved));
    }

    // Fixed-function multisample resolves execute in COLOR_ATTACHMENT_OUTPUT for depth/stencil sources too, but
    // a depth/stencil resolve target's `resolveImageLayout` must be a depth/stencil layout
    // (`VUID-VkRenderingInfo-pDepthAttachment-06093`). The use's stage/access stay the resolve policy's colour
    // attachment scope; only the layout follows the paired source's role.
    for (const ResolveAttachment& resolve : rgn.resolveAttachments)
    {
        const auto source = std::find_if(rgn.resourceUses.begin(), rgn.resourceUses.end(),
                                         [&resolve](const ResolvedResourceUse& use)
                                         {
                                             return use.handle == resolve.source &&
                                                    (use.usage == ResourceUsage::COLOR_ATTACHMENT ||
                                                     use.usage == ResourceUsage::PRESENT ||
                                                     use.usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT);
                                         });
        if (source == rgn.resourceUses.end() || source->usage != ResourceUsage::DEPTH_STENCIL_ATTACHMENT) continue;
        for (ResolvedResourceUse& use : rgn.resourceUses)
        {
            if (use.handle == resolve.target && use.usage == ResourceUsage::RESOLVE_ATTACHMENT)
            {
                use.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            }
        }
    }

    // A node's image ranges are declaration-level: validate them against the declared or imported mip/layer
    // counts before the extent loop reads a base mip level. `ValidateNodeAttachmentImageShapes` repeats this
    // check below for the attachment roles.
    ValidateNodeImageSubresourceRanges(nodeName, rgn.resourceUses);

    // One framebuffer per node, so every attachment has to resolve to the same extent (#132). Two
    // different sizes are a declaration error; the render pass would be built from one of them and the
    // other attachment would be the wrong size for it. The extent compared is the one the attachment's base
    // mip covers: attaching mip 1 of an 8x8 image is a 4x4 attachment, not an 8x8 one.
    const ResolvedResourceUse* pFirstAttachment = nullptr;
    VkExtent2D firstAttachmentExtent{0, 0};
    for (const ResolvedResourceUse& use : rgn.resourceUses)
    {
        if (!IsAttachmentUsage(use.usage)) continue;
        const VkExtent2D attachmentExtent = EffectiveAttachmentExtent(use, {use.extent.width, use.extent.height});
        if (pFirstAttachment == nullptr)
        {
            pFirstAttachment = &use;
            firstAttachmentExtent = attachmentExtent;
            continue;
        }
        if (attachmentExtent.width != firstAttachmentExtent.width ||
            attachmentExtent.height != firstAttachmentExtent.height)
        {
            throw std::runtime_error(
                "Node '" + nodeName + "' attaches '" + use.handle + "' at " + std::to_string(attachmentExtent.width) +
                "x" + std::to_string(attachmentExtent.height) + " and '" + pFirstAttachment->handle + "' at " +
                std::to_string(firstAttachmentExtent.width) + "x" + std::to_string(firstAttachmentExtent.height) +
                "; one framebuffer needs one extent.");
        }
    }

    for (const ResolvedResourceUse& use : rgn.resourceUses)
    {
        ValidateImageRoleFormat(nodeName, use, m_services.device->GetPhysicalDevice());
    }

    // An attachment attaches the image's whole-image view, so a multi-mip image would violate dynamic
    // rendering's single-mip attachment rule and a multi-layer image would render only layer 0 while every
    // barrier covers all layers (#404). Rejected here, on the declaration or imported image counts, rather
    // than at the driver's VUID.
    ValidateNodeAttachmentImageShapes(nodeName, rgn.resourceUses);

    // A non-zero stencil clear on a depth-only format has no stencil aspect to receive it; the driver
    // would ignore it silently, so reject the declaration here where the format is resolved.
    if (nodeCreateInfo.depthStencilClearValue.has_value() && nodeCreateInfo.depthStencilClearValue->stencil != 0)
    {
        for (const ResolvedResourceUse& use : rgn.resourceUses)
        {
            if (use.usage != ResourceUsage::DEPTH_STENCIL_ATTACHMENT) continue;
            if (HasStencilAspect(use.format)) continue;
            throw std::runtime_error("Node '" + nodeName + "' sets depthStencilClearValue.stencil = " +
                                     std::to_string(nodeCreateInfo.depthStencilClearValue->stencil) +
                                     " on depth attachment '" + use.handle + "' with depth-only format " +
                                     std::to_string(static_cast<int>(use.format)) +
                                     "; the format has no stencil aspect.");
        }
    }

    rgn.psoDesc = nodeCreateInfo.psoDesc;
    rgn.execute = nodeCreateInfo.execute;
}

void RenderGraphBuilder::Impl::AddDependency(const std::string& fromNode, const std::string& toNode)
{
    if (m_renderGraphNodes.find(fromNode) == m_renderGraphNodes.end())
    {
        throw std::runtime_error("Node '" + fromNode + "' does not exist in the render graph.");
    }

    if (m_renderGraphNodes.find(toNode) == m_renderGraphNodes.end())
    {
        throw std::runtime_error("Node '" + toNode + "' does not exist in the render graph.");
    }

    // CPU nodes are executed host-side before any GPU segment is submitted, so they cannot
    // consume GPU results. Reject the ordering rather than silently running it too early.
    if (m_renderGraphNodes.at(toNode).queueType == QueueType::CPU &&
        m_renderGraphNodes.at(fromNode).queueType != QueueType::CPU)
    {
        throw std::runtime_error("Dependency '" + fromNode + "' -> '" + toNode +
                                 "': CPU nodes run before GPU work is submitted and cannot depend on a GPU node.");
    }

    if (!m_dependencyGraph.AddEdge(fromNode, toNode))
    {
        throw std::runtime_error("Adding dependency from '" + fromNode + "' to '" + toNode +
                                 "' creates a cycle in the render graph.");
    }
}

void RenderGraphBuilder::Impl::ValidateTransientLifetimes(const std::vector<std::string>& executionOrder)
{
    m_transientLiveRanges.clear();
    std::unordered_set<ResourceHandle> written;
    // The subset of `written` that a GPU node wrote. A CPU node runs host-side before any GPU segment is
    // submitted (#379), so its read of a GPU-written transient cannot observe that write; `written` alone
    // cannot tell the two apart.
    std::unordered_set<ResourceHandle> gpuWritten;

    for (size_t nNode = 0; nNode < executionOrder.size(); ++nNode)
    {
        const RenderGraphNode& node = m_renderGraphNodes.at(executionOrder[nNode]);
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            // Imported resources belong to the caller, so their content is not this execution's to
            // produce. That is the whole difference between an import and a graph-owned resource.
            if (m_importedResources.find(use.handle) != m_importedResources.end()) continue;

            const std::optional<ResourceDesc> desc = GetResourceDesc(use.handle);
            if (!desc.has_value()) continue;
            if (std::visit([](const auto& d) { return d.lifetime; }, *desc) != ResourceLifetime::Transient)
            {
                continue;
            }

            // TRANSFER_WRITE counts: a copy or an upload is a write like any other, and leaving it out
            // rejected a graph in which one node's transfer fills a transient and the next reads it -
            // which is what transfer roles are for. Found by the transfer round trip test, and it was
            // reachable before that through DRAW_COMMAND_BUFFER with TRANSFER_WRITE, which no test used.
            const bool bWrites = IsWrite(use.io);
            if (!bWrites && written.find(use.handle) == written.end())
            {
                // Named, because the whole value of the check is telling the author which line is wrong.
                // The message also names the escape, since the mistake is usually a missing Persistent.
                throw std::runtime_error(
                    "Node '" + executionOrder[nNode] + "' reads transient resource '" + use.handle +
                    "' with nothing writing it first. A transient's content is valid only from its first "
                    "write within one execution, so this read would take whatever the memory happens to "
                    "hold. Declare it Persistent if it is meant to carry content across executions.");
            }
            if (!bWrites && node.queueType == QueueType::CPU && gpuWritten.find(use.handle) != gpuWritten.end())
            {
                // #379: the writer is a GPU node, so the value only exists after that node's segment is
                // submitted - which is after every CPU node has run. Name the reader, the resource and the
                // reason, then point at the two ways out.
                throw std::runtime_error(
                    "Node '" + executionOrder[nNode] + "' reads transient resource '" + use.handle +
                    "' after a GPU node wrote it. CPU nodes run host-side before any GPU segment is "
                    "submitted, so they cannot observe the GPU write and would read whatever the memory "
                    "happens to hold. Do the read in a GPU node, or carry the value through a Persistent "
                    "resource.");
            }
            if (bWrites)
            {
                written.insert(use.handle);
                if (node.queueType != QueueType::CPU)
                {
                    gpuWritten.insert(use.handle);
                }
            }

            // The live interval. A read cannot come before the first write in a graph that passed the
            // check above, so the first use is a write and the two definitions coincide here.
            auto it = m_transientLiveRanges.find(use.handle);
            if (it == m_transientLiveRanges.end())
            {
                m_transientLiveRanges.emplace(use.handle, TransientLiveRange{nNode, nNode});
            }
            else
            {
                it->second.lastUse = nNode;
            }
        }
    }
}

void RenderGraphBuilder::Impl::DestroyAliasedTransients()
{
    // The caller must have drained the executor: Build() waits when the plan changes, and the destructor
    // waits before calling this. An execution in flight may still read these blocks through descriptors
    // it already recorded. Resources first, then memory, per slot - a block cannot be released while a
    // resource is still bound to it, which is the order VMA's own implementation uses.
    for (TransientSlotStorage& storage : m_transientSlots)
    {
        storage.buffers.clear();
        // Per-subresource attachment views name this slot's transient images: destroy the views before the
        // images they were created from, exactly as each image's own whole-image view is destroyed first.
        for (const auto& entry : storage.images)
        {
            DestroyAttachmentViewsForImage(entry.second->getImage());
        }
        storage.images.clear();
        for (GraphMemoryBlock& block : storage.blocks) m_services.resourceAllocator->FreeAliasingBlock(block);
        storage.blocks.clear();
    }
    m_transientSlots.clear();
    m_transientMemoryPlan = TransientMemoryPlan{};
    m_transientPlanKey.clear();
    m_aliasHandoverSources.clear();
}

std::vector<RenderGraphBuilder::Impl::TransientPlanInput> RenderGraphBuilder::Impl::GatherTransientPlanInputs(
    const std::vector<std::string>& executionOrder) const
{
    // A resource may share a slot only with one whose uses run on the same Vulkan queue, and never if it has a
    // host-side use. Within one queue the graph orders the hand-over explicitly, from the previous member's last
    // use to the next member's first use (`GatherAliasHandoverSources`); across queues nothing does, because the
    // executor inserts a wait only for a *shared handle* and an aliased pair is two handles. A host write is
    // excluded for the same reason: CPU nodes (and host-mapped callbacks) run before the execution's GPU work is
    // submitted, so a later member's host write could land before the previous member's GPU use, and no device
    // barrier can order that. So each resource is given the queue its GPU uses run on, or none for a host-only
    // one, and one used on more than one queue or host-side is marked as sharing with nothing. The queue, not
    // the family, is the domain: compute (RADV family 1 queue 0) and transfer (family 1 queue 1) share a
    // family but not a queue.
    std::unordered_map<ResourceHandle, uint64_t> transientFamily;
    std::unordered_set<ResourceHandle> spansFamilies;
    std::unordered_set<ResourceHandle> hostWritten;
    for (const std::string& nodeName : executionOrder)
    {
        const RenderGraphNode& node = m_renderGraphNodes.at(nodeName);
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            if (node.queueType == QueueType::CPU || use.io == ResourceIOType::HOST_WRITE)
            {
                hostWritten.insert(use.handle);
            }
        }
        if (node.queueType == QueueType::CPU) continue;
        const RenderGraphQueueFamilies families = GetQueueFamilies();
        // Sharing domain is the exact queue, not only the queue family: on RADV compute (family 1 queue 0)
        // and transfer (family 1 queue 1) share a family but are different queues, and the graph does not
        // insert a wait for an aliased pair of resources (they are two handles). Two transients whose uses
        // run on different queues therefore must not share a slot, or the successor could overwrite bytes
        // the predecessor is still using.
        const uint64_t domain =
            GetQueueIdentity(GetQueueKey(node.queueType, node.async, families.bAsyncTransferQueue), families);
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            const auto [it, inserted] = transientFamily.emplace(use.handle, domain);
            if (!inserted && it->second != domain) spansFamilies.insert(use.handle);
        }
    }

    std::vector<TransientPlanInput> inputs;
    inputs.reserve(m_resourceDescRegistry.size());
    for (const auto& [handle, desc] : m_resourceDescRegistry)
    {
        if (!IsAliasedTransient(desc)) continue;
        if (m_importedResources.find(handle) != m_importedResources.end()) continue;

        const auto liveRange = m_transientLiveRanges.find(handle);
        if (liveRange == m_transientLiveRanges.end()) continue;

        TransientPlanInput input;
        input.handle = handle;
        input.desc = desc;
        if (m_heapBoundBufferHandles.find(handle) != m_heapBoundBufferHandles.end())
        {
            // The heap binds this transient's device address, so its allocation carries the bit the
            // caller did not have to declare (#337). Checked before allocation, so the plan key, the
            // create info and the descriptor all see the same effective usage.
            if (auto* pBufferDesc = std::get_if<BufferResourceDesc>(&input.desc))
            {
                pBufferDesc->usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
            }
        }
        input.liveRange = liveRange->second;
        // Domain 0 is "no GPU use", so a single queue is stored one-based to keep the two apart.
        const auto familyIt = transientFamily.find(handle);
        input.sharingDomain = (familyIt == transientFamily.end()) ? 0u : static_cast<uint64_t>(1u) + familyIt->second;
        input.canShareSlot =
            spansFamilies.find(handle) == spansFamilies.end() && hostWritten.find(handle) == hostWritten.end();
        inputs.push_back(input);
    }

    // Sorted by handle, not left in registry order: an unordered_map's iteration order is not part of the
    // declaration, and the key must not change because a rehash happened.
    std::sort(inputs.begin(), inputs.end(),
              [](const TransientPlanInput& a, const TransientPlanInput& b) { return a.handle < b.handle; });
    return inputs;
}

std::unordered_map<ResourceHandle, RenderGraphBuilder::Impl::AliasHandoverSource>
RenderGraphBuilder::Impl::GatherAliasHandoverSources(const std::vector<std::string>& executionOrder) const
{
    std::unordered_map<ResourceHandle, AliasHandoverSource> sources;
    const std::vector<TransientAliasHandover> handovers = TransientAliasHandovers(m_transientMemoryPlan);
    if (handovers.empty()) return sources;

    std::unordered_set<ResourceHandle> predecessors;
    for (const TransientAliasHandover& handover : handovers)
    {
        predecessors.insert(handover.from);
    }

    // Find each predecessor's last use in execution order. The planner shares a slot only between resources
    // with GPU uses on one Vulkan queue and host-written resources are excluded, so this is a GPU use and the
    // last one recorded for that resource before the successor's first node.
    std::unordered_map<ResourceHandle, AliasHandoverSource> lastUse;
    const VkPipelineStageFlags2 supportedStages = SupportedStages();
    for (const std::string& nodeName : executionOrder)
    {
        const RenderGraphNode& node = m_renderGraphNodes.at(nodeName);
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            if (predecessors.find(use.handle) == predecessors.end()) continue;
            lastUse[use.handle] = AliasHandoverSource{.stages = use.stages & supportedStages, .access = use.access};
        }
    }

    for (const TransientAliasHandover& handover : handovers)
    {
        const auto it = lastUse.find(handover.from);
        if (it == lastUse.end())
        {
            throw std::runtime_error("Aliased transient '" + handover.to + "' follows '" + handover.from +
                                     "' in a memory slot, but the previous occupant has no recorded use to wait "
                                     "for.");
        }
        sources.emplace(handover.to, it->second);
    }
    return sources;
}

std::string RenderGraphBuilder::Impl::MakeTransientPlanKey(const std::vector<TransientPlanInput>& inputs) const
{
    // A byte string rather than a hash, like the pipeline key: two different declarations must not be able
    // to collide into reusing the wrong arena.
    std::string key;
    AppendPipelineKey(key, m_executor.GetInFlightCount());
    AppendPipelineKey(key, static_cast<uint64_t>(inputs.size()));
    for (const TransientPlanInput& input : inputs)
    {
        AppendPipelineKey(key, static_cast<uint64_t>(input.handle.size()));
        key.append(input.handle);
        if (const auto* pBufferDesc = std::get_if<BufferResourceDesc>(&input.desc))
        {
            AppendPipelineKey(key, uint8_t{0});
            AppendPipelineKey(key, pBufferDesc->count);
            AppendPipelineKey(key, pBufferDesc->stride);
            AppendPipelineKey(key, static_cast<uint32_t>(pBufferDesc->usage));
            AppendPipelineKey(key, static_cast<uint32_t>(pBufferDesc->memoryProperties));
        }
        else
        {
            const auto& imageDesc = std::get<ImageResourceDesc>(input.desc);
            AppendPipelineKey(key, uint8_t{1});
            AppendPipelineKey(key, static_cast<uint32_t>(imageDesc.format));
            AppendPipelineKey(key, imageDesc.extent.width);
            AppendPipelineKey(key, imageDesc.extent.height);
            AppendPipelineKey(key, imageDesc.mips);
            AppendPipelineKey(key, imageDesc.layers);
            AppendPipelineKey(key, static_cast<uint32_t>(imageDesc.sampleCount));
            AppendPipelineKey(key, static_cast<uint32_t>(imageDesc.usage));
        }
        AppendPipelineKey(key, static_cast<uint64_t>(input.liveRange.firstUse));
        AppendPipelineKey(key, static_cast<uint64_t>(input.liveRange.lastUse));
        AppendPipelineKey(key, input.sharingDomain);
        AppendPipelineKey(key, static_cast<uint8_t>(input.canShareSlot));
    }
    return key;
}

RenderGraphBuilder::Impl::TransientSlotStorage RenderGraphBuilder::Impl::CreateTransientSlotStorage(
    const std::vector<TransientPlanInput>& inputs, std::vector<TransientMemoryRequest>* pRequests)
{
    TransientSlotStorage storage;
    for (const TransientPlanInput& input : inputs)
    {
        VkMemoryRequirements requirements = {};
        TransientMemoryClass classKey;

        if (const auto* pBufferDesc = std::get_if<BufferResourceDesc>(&input.desc))
        {
            const VkDeviceSize nSize = pBufferDesc->count * pBufferDesc->stride;
            auto resource =
                std::make_unique<TransientBufferResource>(nSize, pBufferDesc->usage, pBufferDesc->memoryProperties,
                                                          *m_services.resourceAllocator, *m_services.device);
            VkBuffer buffer = m_services.resourceAllocator->CreateUnboundBuffer(nSize, pBufferDesc->usage);
            resource->Adopt(buffer);
            requirements = m_services.resourceAllocator->QueryBufferRequirements(buffer);
            classKey = ClassOf(input.desc, requirements.memoryTypeBits);
            // #381 is handled at the declaration line: ValidateResourceDesc rejects an Auto* memory usage on a
            // transient buffer by name, so this generic allocation path never has to resolve one.
            storage.buffers.emplace(input.handle, std::move(resource));
        }
        else
        {
            const auto& imageDesc = std::get<ImageResourceDesc>(input.desc);
            // The same create-info computation the persistent path uses, from the same function: an
            // image's aliasing class is its create info, so the two paths must not be able to disagree.
            const VkImageCreateInfo imageInfo = MakeImageCreateInfo(m_services.device->GetPhysicalDevice(), imageDesc);
            auto resource =
                std::make_unique<TransientImageResource>(imageInfo, *m_services.resourceAllocator, *m_services.device);
            VkImage image = m_services.resourceAllocator->CreateUnboundImage(resource->ImageInfoForCreate());
            resource->Adopt(image);
            requirements = m_services.resourceAllocator->QueryImageRequirements(image);
            classKey = ClassOf(input.desc, requirements.memoryTypeBits);
            // Images have no memory usage in their declaration, and a render target's storage is
            // device-local by definition, so the block's usage is not something the caller chose here.
            classKey.memoryUsage = GraphMemoryUsage::GpuOnly;
            storage.images.emplace(input.handle, std::move(resource));
        }

        if (pRequests == nullptr) continue;
        TransientMemoryRequest request;
        request.handle = input.handle;
        request.classKey = classKey;
        request.size = requirements.size;
        request.alignment = requirements.alignment;
        request.memoryTypeBits = requirements.memoryTypeBits;
        request.firstUse = input.liveRange.firstUse;
        request.lastUse = input.liveRange.lastUse;
        request.sharingDomain = input.sharingDomain;
        request.canShareSlot = input.canShareSlot;
        pRequests->push_back(std::move(request));
    }
    return storage;
}

void RenderGraphBuilder::Impl::AllocateAndBindTransientBlocks(TransientSlotStorage& storage)
{
    for (const TransientMemoryBlock& block : m_transientMemoryPlan.blocks)
    {
        VkMemoryRequirements blockRequirements = {};
        blockRequirements.size = block.size;
        blockRequirements.alignment = block.alignment;
        blockRequirements.memoryTypeBits = block.memoryTypeBits;

        const GraphMemoryBlock allocation =
            m_services.resourceAllocator->AllocateAliasingBlock(blockRequirements, block.classKey.memoryUsage);
        storage.blocks.push_back(allocation);

        for (const TransientMemorySlot& slot : block.slots)
        {
            for (const ResourceHandle& member : slot.members)
            {
                if (block.classKey.isImage)
                {
                    TransientImageResource* pResource = storage.images.at(member).get();
                    m_services.resourceAllocator->BindImageToBlock(pResource->getImage(), allocation, slot.offset);
                    // After the bind, never before: a view of an image with no memory bound is a validation
                    // error, and it is the one order this path has to get right.
                    pResource->CreateView();
                    continue;
                }
                TransientBufferResource* pResource = storage.buffers.at(member).get();
                m_services.resourceAllocator->BindBufferToBlock(pResource->buffer(), allocation, slot.offset);
                // Told now rather than at creation: the offset is what the plan just decided, and it is
                // what `Map` needs to find this resource's bytes inside the block.
                pResource->BindTo(allocation, slot.offset);
            }
        }
    }
}

void RenderGraphBuilder::Impl::BuildAliasedTransients(const std::vector<TransientPlanInput>& inputs,
                                                      const std::string& planKey)
{
    const uint32_t slotCount = m_executor.GetInFlightCount();
    if (planKey == m_transientPlanKey && m_transientSlots.size() == slotCount)
    {
        // The arenas already match this declaration. A per-frame Build() must reach here: recreating them
        // would free memory a previous execution may still be reading, and would defeat the point of a
        // build cache.
        return;
    }

    // A changed plan invalidates storage that in-flight executions may still reference through recorded
    // descriptors and barriers. Build() drains before it destroys the compiled graph; this is the same
    // contract at the point the storage actually goes away.
    DestroyAliasedTransients();

    // Slot 0 is created first because the plan needs the resources' device-queried requirements. Every
    // other slot then binds its own resources at the same planned offsets: the plan is shared, storage is
    // not.
    std::vector<TransientMemoryRequest> requests;
    requests.reserve(inputs.size());
    m_transientSlots.resize(slotCount);
    m_transientSlots[0] = CreateTransientSlotStorage(inputs, &requests);
    m_transientMemoryPlan = PlanTransientMemory(requests);
    AllocateAndBindTransientBlocks(m_transientSlots[0]);
    for (uint32_t slot = 1; slot < slotCount; ++slot)
    {
        m_transientSlots[slot] = CreateTransientSlotStorage(inputs, nullptr);
        AllocateAndBindTransientBlocks(m_transientSlots[slot]);
    }
    // Set only after every slot is complete: a build that throws part-way leaves this empty, so the next
    // Build cannot mistake a partial set of arenas for a match and reuse it.
    m_transientPlanKey = planKey;
}

void RenderGraphBuilder::Impl::Build()
{
    // Rebuilt below from this build's plan. Cleared first so a failed `Build()` cannot leave a previous
    // build's whole-image fallback set behind.
    m_wholeImageFallbackHandles.clear();
    if (m_dependencyGraph.HasCycle())
    {
        throw std::runtime_error("Render graph contains a cycle!");
    }

    std::vector<std::string> executionOrder = m_dependencyGraph.TopologicalSort();
    if (executionOrder.size() != m_renderGraphNodes.size())
    {
        throw std::runtime_error("Render graph contains a cycle; topological sort is incomplete.");
    }

    // Before allocating anything: a declaration error should not cost an allocation, and this needs only
    // the order and the declarations.
    ValidateTransientLifetimes(executionOrder);
    // Image use ranges and attachment shape are declaration-level too: a declaration changed since `AddNode`,
    // or an imported image re-pointed before this build, is rejected before any allocation. The check begins
    // with subresource-range bounds and then applies the rendered-attachment single-mip/single-layer rule.
    // `Execute` repeats it for an import re-pointed between executions without a rebuild (#83, #404).
    for (const std::string& nodeName : executionOrder)
    {
        ValidateNodeAttachmentImageShapes(nodeName, m_renderGraphNodes.at(nodeName).resourceUses);
    }
    // Sample counts and resolve pairings are declaration-level too, and each depends on the device: every
    // rendered attachment of one node must share one sample count
    // (`VUID-VkRenderingInfo-multisampledRenderToSingleSampled-06857`), a graphics pipeline's
    // `rasterizationSamples` must equal that count (`VUID-vkCmdDraw-multisampledRenderToSingleSampled-07285`
    // and `-07286`), a resolve pairing must be compatible, and the device must support every declared and
    // resolved format/sample-count pair. All of it runs before any allocation.
    ValidateImageDeclarationSampleSupport();
    for (const std::string& nodeName : executionOrder)
    {
        const RenderGraphNode& node = m_renderGraphNodes.at(nodeName);
        const std::optional<uint8_t> pipelineSampleCount =
            (node.queueType == QueueType::GRAPHICS && !node.graphicsStages.empty())
                ? std::optional<uint8_t>(node.psoDesc.multisampleState.sampleCount)
                : std::nullopt;
        ValidateNodeAttachmentSampleSupport(nodeName, node.resourceUses);
        ValidateNodeAttachmentSampleCounts(nodeName, node.resourceUses, pipelineSampleCount, std::nullopt);
        ValidateNodeResolveAttachments(nodeName, node.resourceUses, node.resolveAttachments, true);
    }
    // Heap prerequisites are declaration-level too: imported buffers must carry the device-address bit,
    // buffer ranges are checked against their buffers and the device limits, graph-owned heap buffers are
    // recorded so their allocation gains the bit, and the per-execution ring requirement is compared with
    // the heap's configured capacity. All of it runs before any allocation or descriptor is made (#337,
    // #339, #340).
    ValidateHeapBufferRequirements(executionOrder);
    ValidateHeapRingCapacity(executionOrder);

    // Decide whether the transient arenas still match this declaration *before* tearing anything down.
    // Both passes are pure: no resource is created to answer the question. An unchanged key is what lets
    // a per-frame Build() keep the arenas a previous execution may still be reading; a changed key
    // invalidates them, so every execution has to finish before the compiled graph or the storage is
    // destroyed. The wait is explicit here rather than accidental inside the teardown.
    const std::vector<TransientPlanInput> transientInputs = GatherTransientPlanInputs(executionOrder);
    const std::string transientPlanKey = MakeTransientPlanKey(transientInputs);
    if (transientPlanKey != m_transientPlanKey || m_transientSlots.size() != m_executor.GetInFlightCount())
    {
        m_executor.WaitIdle();
    }

    // Every compiled pipeline is cache-borrowed now - graphics, compute and ray tracing alike (#253) - so
    // this destroy releases node metadata and leaves the pipeline handles to the cache. The drain above is
    // about transient storage, not about a pipeline.
    m_compiledGraph.Destroy(m_vkDevice);
    m_compiledGraph.ReserveNodes(m_renderGraphNodes.size());

    // The per-execution rings live in the heap service, whose slot count was fixed at Initialize;
    // a builder that runs further ahead than that would call BeginExecution on a slot the rings do not
    // have. Report the mismatch at Build rather than from a node's Execute.
    if (m_services.descriptorHeap != nullptr &&
        m_executor.GetInFlightCount() > m_services.descriptorHeap->GetInFlightCount())
    {
        throw std::runtime_error("RenderGraphBuilder: inFlightCount " + std::to_string(m_executor.GetInFlightCount()) +
                                 " exceeds the descriptor heap's " +
                                 std::to_string(m_services.descriptorHeap->GetInFlightCount()) +
                                 " execution slots; initialize the heap with at least that many.");
    }

    // Transients are per execution now: each in-flight slot owns a complete copy of the plan. A graph-owned
    // *Persistent* resource is different - it survives the frame boundary by definition, so there is no
    // per-slot copy to make and two overlapping executions would race a shared write. Refuse it by name
    // instead of letting the hazard reach the GPU; the per-execution alternative is to import the
    // resource and re-point the handle between executions (#83).
    if (m_executor.GetInFlightCount() > 1)
    {
        for (const auto& [handle, desc] : m_resourceDescRegistry)
        {
            if (m_importedResources.find(handle) != m_importedResources.end()) continue;
            if (IsAliasedTransient(desc)) continue;
            throw std::runtime_error(
                "Graph declares persistent graph-owned resource '" + handle +
                "' while inFlightCount > 1; a persistent resource is shared by every execution, so "
                "overlapping executions would write it concurrently. Import a per-execution resource and "
                "re-point it between executions (#83), or use inFlightCount = 1.");
        }
    }

    // Allocate all graph-owned resources before compiling nodes. A buffer transient is skipped here and
    // created unbound below instead: its memory belongs to a block, and the manager's path would give it
    // memory of its own.
    //
    // Reuse is keyed on the declaration, not only the handle (#209): the manager returns an existing
    // resource by name, so a repeated Build() with an unchanged desc keeps it, while a changed extent,
    // format, usage or a size that differs is recreated. The manager remains the owner of a
    // graph-owned resource (the builder destroys only aliased transients); the descriptor cache keys on
    // the resolved resource, not on this name.
    for (const auto& [handle, desc] : m_resourceDescRegistry)
    {
        if (m_importedResources.find(handle) != m_importedResources.end()) continue;
        if (IsAliasedTransient(desc)) continue;
        ResourceDesc effectiveDesc = desc;
        if (m_heapBoundBufferHandles.find(handle) != m_heapBoundBufferHandles.end())
        {
            if (auto* pBufferDesc = std::get_if<BufferResourceDesc>(&effectiveDesc))
            {
                pBufferDesc->usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
            }
        }
        auto existing = m_ownedResources.find(handle);
        if (existing != m_ownedResources.end())
        {
            if (ResourceMatchesDesc(m_services.device->GetPhysicalDevice(), *existing->second, effectiveDesc))
            {
                continue;
            }
            // The old resource may still be read by the previous execution: Build() can follow a
            // non-blocking Execute(). Wait until the GPU is done before freeing it, then drop the
            // descriptor cache so the next compile cannot hand out a slot that still names the old
            // resource. #40 replaces the wait with a retire behind the execution timeline.
            m_executor.WaitIdle();
            DestroyCachedPipelines();
            ReleaseCachedDescriptors();
            // Per-subresource attachment views name the old image; the GPU is idle, so they go with it.
            if (existing->second != nullptr && existing->second->GetResourceKind() == ResourceKind::IMAGE)
            {
                DestroyAttachmentViewsForImage(static_cast<const IGraphImage*>(existing->second.get())->getImage());
            }
            m_ownedResources.erase(existing);
        }
        m_ownedResources.emplace(handle, AllocateResource(effectiveDesc, *m_services.resourceAllocator,
                                                          m_services.device->GetPhysicalDevice(), handle));
    }
    BuildAliasedTransients(transientInputs, transientPlanKey);
    // The plan's slots are in hand-over order; record each successor's source scope before any execution so
    // `Execute` can seed the first-use barriers (#366).
    m_aliasHandoverSources = GatherAliasHandoverSources(executionOrder);

    // With every resource resolved, the static-descriptor ledger is exact: cached slots plus the distinct
    // new descriptors the compiled nodes will acquire. Failing here reports the graph's requirement and
    // the configured capacity instead of letting the first over-capacity acquisition report neither (#340).
    ValidateHeapStaticCapacity(executionOrder);

    try
    {
        std::unordered_map<ResourceHandle, uint32_t> resourceCurrentVersions;
        for (const auto& nodeName : executionOrder)
        {
            // Update handle versions
            auto& node = m_renderGraphNodes.at(nodeName);
            for (auto& resource : node.resourceUses)
            {
                ResourceHandle handle = std::string(resource.handle);
                if (resourceCurrentVersions.find(handle) == resourceCurrentVersions.end())
                {
                    resourceCurrentVersions[handle] = 0;
                }
                else
                {
                    resource.version = resourceCurrentVersions[handle];
                    if (IsWrite(resource.io))
                    {
                        resourceCurrentVersions[handle]++;
                    }
                }
            }

            // Compile RenderGraphNode
            m_compiledGraph.AddNode(CompileRenderGraphNode(node));
        }

        // Derive the scheduling plan (queue segments + cross-queue transfers) once, so Execute() reads
        // it rather than recomputing it every frame.
        //
        // The plan freezes the device's queue family indices, so it must be rebuilt if the device
        // changes. Today Build() always reruns after a device change (a builder is recreated), but a
        // caller that reused a compiled graph across devices would have to rebuild it.
        m_compiledGraph.RebuildExecutionPlan(GetQueueFamilies());

        // Whole-image fallback set (#404, M12b): a transient image that shares its aliasing slot with another
        // transient, or an image the plan hands between queue families, cannot be tracked per subresource
        // safely. Mark both ends of every aliasing hand-over (the predecessor's memory is reused, and the
        // successor's first use must wait for the predecessor's whole use) and every transferred resource. A
        // host write marks the same fallback on the state itself at `Execute`.
        m_wholeImageFallbackHandles.clear();
        for (const TransientAliasHandover& handover : TransientAliasHandovers(m_transientMemoryPlan))
        {
            m_wholeImageFallbackHandles.insert(handover.from);
            m_wholeImageFallbackHandles.insert(handover.to);
        }
        for (const RenderGraphQueueTransfer& transfer : m_compiledGraph.GetExecutionPlan().transfers)
        {
            m_wholeImageFallbackHandles.insert(transfer.handle);
        }
        for (const RenderGraphCrossExecutionTransfer& transfer : m_compiledGraph.GetExecutionPlan().crossExecution)
        {
            m_wholeImageFallbackHandles.insert(transfer.handle);
        }

        // Keep the cross-execution ownership state only for resources whose plan route still ends in the
        // family that recorded the release. An unchanged per-frame Build() preserves it exactly; a rebuild
        // that removes a resource or changes its queue route drops the stale seed instead of emitting an
        // acquire from a family that no longer owns it. A plan change that alters a live resource's first or
        // last family is a documented constraint: the caller must keep its ownership consistent.
        std::unordered_map<ResourceHandle, std::pair<uint32_t, uint32_t>> crossExecutionRoute;
        for (const RenderGraphCrossExecutionTransfer& transfer : m_compiledGraph.GetExecutionPlan().crossExecution)
        {
            crossExecutionRoute[transfer.handle] = {transfer.lastFamily, transfer.firstFamily};
        }
        const auto prunePending =
            [&crossExecutionRoute](std::unordered_map<ResourceHandle, PendingCrossExecutionAcquire>& pending)
        {
            for (auto it = pending.begin(); it != pending.end();)
            {
                const auto route = crossExecutionRoute.find(it->first);
                if (route == crossExecutionRoute.end() || route->second.first != it->second.producerFamily ||
                    route->second.second != it->second.consumerFamily)
                {
                    it = pending.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        };
        prunePending(m_pendingCrossExecutionAcquire);
        m_pendingTransientCrossExecution.resize(m_executor.GetInFlightCount());
        for (auto& pending : m_pendingTransientCrossExecution) prunePending(pending);
    }
    catch (...)
    {
        // A build that fails leaves an *empty* graph, not a partial one. The nodes compiled before the
        // failing one are destroyed here rather than whenever the builder happens to be destroyed, and the
        // failing node's own objects were released by its compile guard. Two reasons this matters: a graph
        // holding half a pass list is one Execute() would run with a plan that was never derived, and the
        // objects in it would otherwise still be alive when the device is destroyed, which is exactly the
        // leaked-object error that erases the diagnostic this issue exists to deliver.
        m_wholeImageFallbackHandles.clear();
        m_compiledGraph.Destroy(m_vkDevice);
        throw;
    }
}

bool RenderGraphBuilder::Impl::BeginRendering(VkCommandBuffer cmdBuf, const CompiledRenderGraphNode& rgn,
                                              RenderGraphNodeContext& /*ctx*/, AttachmentWriteSet& alreadyWritten,
                                              std::vector<VkRenderingAttachmentInfo>& colorAttachments,
                                              std::vector<VkClearValue>& clearValues)
{
    colorAttachments.clear();
    clearValues.clear();

    VkRenderingAttachmentInfo depthAttachment{};
    VkRenderingAttachmentInfo stencilAttachment{};
    bool hasDepth = false;
    bool hasStencil = false;
    VkExtent2D renderArea{0, 0};

    uint32_t clearIndex = 0;
    for (const auto& use : rgn.resourceUses)
    {
        if (use.usage != ResourceUsage::COLOR_ATTACHMENT && use.usage != ResourceUsage::DEPTH_STENCIL_ATTACHMENT &&
            use.usage != ResourceUsage::PRESENT)
        {
            continue;
        }

        const IGraphResource* pResource = ResolveResource(use.handle);
        if (pResource == nullptr || pResource->GetResourceKind() != ResourceKind::IMAGE) continue;
        const auto* image = static_cast<const IGraphImage*>(pResource);

        // The effective range identifies this attachment's first-write state and drives the per-use view:
        // a ranged use attaches only its rectangle, so a node attaching mip 0 and another attaching mip 1 are
        // two distinct first writes, each cleared once.
        const ImageSubresourceRange effectiveRange =
            ResolveEffectiveImageRange(use, image->GetImageMipCount(), image->GetImageLayerCount());
        const AttachmentWriteKey writeKey{.handle = use.handle,
                                          .baseMip = effectiveRange.baseMip,
                                          .mipCount = effectiveRange.mipCount,
                                          .baseLayer = effectiveRange.baseLayer,
                                          .layerCount = effectiveRange.layerCount};

        VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        attachment.imageView = ResolveAttachmentView(rgn.name, use, *image);
        attachment.imageLayout = use.usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT
                                     ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                                     : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        // A paired resolve fills this attachment's `resolveMode`, `resolveImageView` and `resolveImageLayout`,
        // so the resolve runs at the end of this dynamic-rendering instance. The target's view is resolved the
        // same way any per-use image view is (the M12a/M12b single-mip/single-layer rules apply to it), and its
        // write is recorded in `alreadyWritten` so a later attachment write does not clear over the result.
        const auto resolveEntry =
            std::find_if(rgn.resolveAttachments.begin(), rgn.resolveAttachments.end(),
                         [&use](const ResolveAttachment& entry) { return entry.source == use.handle; });
        VkImageView resolveView = VK_NULL_HANDLE;
        VkImageLayout resolveLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (resolveEntry != rgn.resolveAttachments.end())
        {
            const auto targetUse = std::find_if(rgn.resourceUses.begin(), rgn.resourceUses.end(),
                                                [&resolveEntry](const ResolvedResourceUse& candidate) {
                                                    return candidate.handle == resolveEntry->target &&
                                                           candidate.usage == ResourceUsage::RESOLVE_ATTACHMENT;
                                                });
            const IGraphResource* pTargetResource = ResolveResource(resolveEntry->target);
            if (targetUse == rgn.resourceUses.end() || pTargetResource == nullptr ||
                pTargetResource->GetResourceKind() != ResourceKind::IMAGE)
            {
                throw std::runtime_error("Node '" + rgn.name + "' resolves attachment '" + use.handle +
                                         "' into target '" + resolveEntry->target +
                                         "', but the target does not resolve to an image with a RESOLVE_ATTACHMENT "
                                         "use; Build()/Execute() validate resolve pairings before recording, so the "
                                         "target was changed after validation.");
            }
            const auto* targetImage = static_cast<const IGraphImage*>(pTargetResource);
            resolveView = ResolveAttachmentView(rgn.name, *targetUse, *targetImage);
            resolveLayout = targetUse->imageLayout;
            const ImageSubresourceRange targetRange = ResolveEffectiveImageRange(
                *targetUse, targetImage->GetImageMipCount(), targetImage->GetImageLayerCount());
            alreadyWritten.insert(AttachmentWriteKey{.handle = targetUse->handle,
                                                     .baseMip = targetRange.baseMip,
                                                     .mipCount = targetRange.mipCount,
                                                     .baseLayer = targetRange.baseLayer,
                                                     .layerCount = targetRange.layerCount});
        }
        const auto applyResolve = [&resolveView, &resolveLayout](VkRenderingAttachmentInfo& info, ResolveMode mode)
        {
            if (mode == ResolveMode::NONE)
            {
                info.resolveMode = VK_RESOLVE_MODE_NONE;
                info.resolveImageView = VK_NULL_HANDLE;
                info.resolveImageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                return;
            }
            info.resolveMode = ToVkResolveMode(mode);
            info.resolveImageView = resolveView;
            info.resolveImageLayout = resolveLayout;
        };
        if (resolveEntry != rgn.resolveAttachments.end())
        {
            applyResolve(attachment, resolveEntry->mode);
        }

        const bool firstWrite = alreadyWritten.find(writeKey) == alreadyWritten.end();
        // Clear only a pure first write. A READ_WRITE (or READ) attachment means "keep what is
        // already there", e.g. blending on top of a previous pass, so it must LOAD.
        const bool bClearAttachment = firstWrite && use.io == ResourceIOType::WRITE;
        attachment.loadOp = bClearAttachment ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        if (bClearAttachment)
        {
            VkClearValue clearValue{};
            if (use.usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT)
            {
                // The default keeps the graph's historical depth clear; a reversed-Z node declares
                // `{.depth = 0.0f, .stencil = 0}` through RenderGraphNodeCreateInfo.
                clearValue.depthStencil = rgn.depthStencilClearValue.value_or(VkClearDepthStencilValue{1.0f, 0});
            }
            else if (clearIndex < rgn.attachmentClearValues.size())
            {
                clearValue = rgn.attachmentClearValues[clearIndex++];
            }
            attachment.clearValue = clearValue;
            alreadyWritten.insert(writeKey);
        }
        else if (use.usage == ResourceUsage::COLOR_ATTACHMENT || use.usage == ResourceUsage::PRESENT)
        {
            ++clearIndex;
        }

        if (use.usage == ResourceUsage::DEPTH_STENCIL_ATTACHMENT)
        {
            depthAttachment = attachment;
            hasDepth = true;
            // A combined depth+stencil attachment is also the stencil attachment: dynamic rendering
            // ignores the view's aspectMask and treats the stencil attachment as stencil. The same view
            // therefore serves both pointers, and the declared depth/stencil clear value reaches both.
            if (HasStencilAspect(image->GetImageFormat()))
            {
                stencilAttachment = attachment;
                if (resolveEntry != rgn.resolveAttachments.end())
                {
                    applyResolve(stencilAttachment, resolveEntry->stencilMode);
                }
                hasStencil = true;
            }
        }
        else
        {
            colorAttachments.push_back(attachment);
        }

        if (renderArea.width == 0 && renderArea.height == 0)
        {
            // The attachment image is authoritative: an imported image (a swapchain target) can change
            // extent between builds while a declaration-time `use.extent` stays at the old size, and a
            // render area larger than the image view is a validation error (VUID-VkRenderingInfo-pNext-06079).
            // A ranged attachment covers only the selected mip level's extent, so the render area is that
            // mip's extent rather than the image's base extent.
            const VkExtent2D imageExtent = image->GetImageExtent();
            const VkExtent2D renderedExtent = imageExtent.width > 0 && imageExtent.height > 0
                                                  ? EffectiveAttachmentExtent(use, imageExtent)
                                                  : VkExtent2D{use.extent.width, use.extent.height};
            renderArea = renderedExtent;
        }
    }

    if (colorAttachments.empty() && !hasDepth) return false;

    VkRenderingInfo renderingInfo{VK_STRUCTURE_TYPE_RENDERING_INFO};
    renderingInfo.renderArea = {.offset = {0, 0}, .extent = renderArea};
    renderingInfo.layerCount = 1;
    renderingInfo.colorAttachmentCount = static_cast<uint32_t>(colorAttachments.size());
    renderingInfo.pColorAttachments = colorAttachments.empty() ? nullptr : colorAttachments.data();
    if (hasDepth) renderingInfo.pDepthAttachment = &depthAttachment;
    if (hasStencil) renderingInfo.pStencilAttachment = &stencilAttachment;

    vkCmdBeginRendering(cmdBuf, &renderingInfo);

    // Viewport / scissor from the render area.
    VkViewport viewport = {0.0F, 0.0F, static_cast<float>(renderArea.width), static_cast<float>(renderArea.height),
                           0.0F, 1.0F};
    VkRect2D scissor = {{0, 0}, renderArea};
    vkCmdSetViewport(cmdBuf, 0, 1, &viewport);
    vkCmdSetScissor(cmdBuf, 0, 1, &scissor);

    // Dynamic depth bias, blend constants and vertex input belong to the node declaration: the graph sets
    // the declared values here, before the node's work, and a node callback may override them with the
    // matching vkCmdSet* call before its draws. Pipelines that did not enable the dynamic state ignore
    // these calls. Callback-owned dynamic states (cull mode, line width...) are set by the node callback.
    if (rgn.dynamicDepthBias)
    {
        vkCmdSetDepthBias(cmdBuf, rgn.depthBiasConstant, rgn.depthBiasClamp, rgn.depthBiasSlope);
    }
    if (rgn.dynamicBlendConstants)
    {
        vkCmdSetBlendConstants(cmdBuf, rgn.blendConstants.data());
    }
    if (rgn.dynamicVertexInput)
    {
        if (VkExt::vkCmdSetVertexInputEXT == nullptr)
        {
            throw std::runtime_error(
                "Node '" + rgn.name +
                "' lists DynamicState::VERTEX_INPUT, but vkCmdSetVertexInputEXT was not resolved; the device "
                "must enable VK_EXT_vertex_input_dynamic_state for a dynamic vertex input state.");
        }
        std::vector<VkVertexInputBindingDescription2EXT> vkBindings;
        vkBindings.reserve(rgn.vertexInputBindings.size());
        for (const VkVertexInputBindingDescription& binding : rgn.vertexInputBindings)
        {
            VkVertexInputBindingDescription2EXT vkBinding{};
            vkBinding.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT;
            vkBinding.binding = binding.binding;
            vkBinding.stride = binding.stride;
            vkBinding.inputRate = binding.inputRate;
            // No vertex-attribute divisor extension is enabled, so every binding uses divisor 1: 1 for
            // VERTEX rate, and the default per-instance divisor for INSTANCE rate.
            vkBinding.divisor = 1;
            vkBindings.push_back(vkBinding);
        }
        std::vector<VkVertexInputAttributeDescription2EXT> vkAttributes;
        vkAttributes.reserve(rgn.vertexInputAttributes.size());
        for (const VkVertexInputAttributeDescription& attribute : rgn.vertexInputAttributes)
        {
            VkVertexInputAttributeDescription2EXT vkAttribute{};
            vkAttribute.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT;
            vkAttribute.location = attribute.location;
            vkAttribute.binding = attribute.binding;
            vkAttribute.format = attribute.format;
            vkAttribute.offset = attribute.offset;
            vkAttributes.push_back(vkAttribute);
        }
        VkExt::vkCmdSetVertexInputEXT(
            cmdBuf, static_cast<uint32_t>(vkBindings.size()), vkBindings.empty() ? nullptr : vkBindings.data(),
            static_cast<uint32_t>(vkAttributes.size()), vkAttributes.empty() ? nullptr : vkAttributes.data());
    }

    return true;
}

void RenderGraphBuilder::Impl::RecordPresentTransition(VkCommandBuffer cmdBuf,
                                                       const std::vector<ResolvedResourceUse>& resourceUses)
{
    std::vector<VkImageMemoryBarrier2> barriers;
    for (const auto& use : resourceUses)
    {
        if (use.usage != ResourceUsage::PRESENT || use.kind != ResourceKind::IMAGE) continue;
        const IGraphResource* pResource = ResolveResource(use.handle);
        if (pResource == nullptr || pResource->GetResourceKind() != ResourceKind::IMAGE) continue;
        const auto* image = static_cast<const IGraphImage*>(pResource);

        // Present transitions only the range the use attached; an absent range stays the whole image (#404).
        const VkImageAspectFlags aspect = AspectForFormat(image->GetImageFormat());
        const ImageSubresourceRange effectiveRange =
            ResolveEffectiveImageRange(use, image->GetImageMipCount(), image->GetImageLayerCount());
        barriers.push_back(DerivePresentTransitionBarrierForRange(image->getImage(),
                                                                  MakeImageSubresourceRange(aspect, effectiveRange)));
    }
    if (barriers.empty()) return;

    VkDependencyInfo dependencyInfo{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependencyInfo.imageMemoryBarrierCount = static_cast<uint32_t>(barriers.size());
    dependencyInfo.pImageMemoryBarriers = barriers.data();
    vkCmdPipelineBarrier2(cmdBuf, &dependencyInfo);
}

void RenderGraphBuilder::Impl::RecordBarriers(VkCommandBuffer cmdBuf,
                                              const std::vector<ResolvedResourceUse>& resourceUses,
                                              uint32_t queueFamily, BarrierObserver* pObserver)
{
    // Everything that decides *which* barriers this node needs lives in `DeriveBarrierBatch`, which is device-free
    // and therefore assertable - the assembly used to be inline here, where dropping an append left the suite green
    // (#160). What remains here is resolving the handles and handing the result to Vulkan.
    const BarrierBatch batch = DeriveBarrierBatch(
        resourceUses, m_resourceAccessStates, queueFamily, SupportedStages(),
        [this](const ResourceHandle& handle)
        {
            BarrierTarget target;
            // Aliasing hand-overs and queue-family transfers stay whole-image (#404, M12b); the builder
            // records both ends of every slot hand-over and every transferred resource in this set at Build.
            target.bWholeImageOnly = m_wholeImageFallbackHandles.find(handle) != m_wholeImageFallbackHandles.end();
            const IGraphResource* pResource = ResolveResource(handle);
            if (pResource == nullptr)
            {
                // Master dropped the barrier here, which leaves a race; recording one with a
                // null handle would be an invalid barrier, which is UB. Neither is a barrier,
                // so a handle that does not resolve is reported - unreachable for a graph that
                // built, since every use was checked at `AddNode`.
                throw std::runtime_error(
                    "Barrier for '" + handle +
                    "' is needed but the resource does not resolve, so no barrier can address it.");
            }
            switch (pResource->GetResourceKind())
            {
                case ResourceKind::IMAGE:
                {
                    const auto* pImage = static_cast<const IGraphImage*>(pResource);
                    target.image = pImage->getImage();
                    target.aspect = AspectForFormat(pImage->GetImageFormat());
                    target.mipLevels = pImage->GetImageMipCount();
                    target.arrayLayers = pImage->GetImageLayerCount();
                    break;
                }
                case ResourceKind::ACCELERATION_STRUCTURE:
                    target.buffer = static_cast<const IGraphAccelerationStructure*>(pResource)->GetBackingBuffer();
                    break;
                case ResourceKind::BUFFER:
                    target.buffer = static_cast<const IGraphBuffer*>(pResource)->buffer();
                    break;
                case ResourceKind::SAMPLER:
                    break;
            }
            return target;
        },
        pObserver, &m_imageSubresourceStates);

    if (batch.images.empty() && batch.buffers.empty() && !batch.memory.has_value()) return;

    VkDependencyInfo dependencyInfo = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependencyInfo.memoryBarrierCount = batch.memory.has_value() ? 1 : 0;
    dependencyInfo.pMemoryBarriers = batch.memory.has_value() ? &batch.memory.value() : nullptr;
    dependencyInfo.bufferMemoryBarrierCount = static_cast<uint32_t>(batch.buffers.size());
    dependencyInfo.pBufferMemoryBarriers = batch.buffers.empty() ? nullptr : batch.buffers.data();
    dependencyInfo.imageMemoryBarrierCount = static_cast<uint32_t>(batch.images.size());
    dependencyInfo.pImageMemoryBarriers = batch.images.empty() ? nullptr : batch.images.data();

    vkCmdPipelineBarrier2(cmdBuf, &dependencyInfo);
}

void RenderGraphBuilder::Impl::RecordQueueTransferBarriers(VkCommandBuffer cmdBuf, uint32_t srcQueueFamily,
                                                           uint32_t dstQueueFamily, bool bAcquire,
                                                           const std::vector<ResourceHandle>& handles,
                                                           BarrierObserver* pObserver)
{
    if (bAcquire)
    {
        // The actual barrier is emitted by RecordBarriers on the first use in this queue. Every transferred
        // resource is in `m_wholeImageFallbackHandles`, so its first use takes the flat whole-image path.
        for (const auto& handle : handles)
        {
            m_resourceAccessStates[handle].pendingAcquireFamily = static_cast<int32_t>(srcQueueFamily);
        }
        return;
    }

    // Release: hand ownership of the resource from the producing queue family to the consumer. The barrier is
    // built by `AppendReleaseTransfer`, which is device-free, so what it records can be asserted without a
    // device - the part that regressed in #153 is the emitted barrier, not the decision to emit one.
    QueueTransferBarriers transferBarriers;
    for (const auto& handle : handles)
    {
        if (m_imageSubresourceStates.find(handle) != m_imageSubresourceStates.end())
        {
            // A queue handover is whole-resource: the release barrier covers the image's full extent, so
            // per-subresource state would leave accesses out of its source scope. The builder puts every
            // transferred image in the whole-image fallback set at Build; reaching here is a broken invariant.
            throw std::runtime_error("Queue handover of '" + handle +
                                     "' is scheduled, but its uses were recorded per subresource; a handover must "
                                     "use whole-image barriers (#404).");
        }
        const IGraphResource* pResource = ResolveResource(handle);
        if (pResource == nullptr)
        {
            // The handle had to resolve to be scheduled at `Build()`, so a null here is a bug rather than
            // something to skip - and skipping is how #153 stayed invisible.
            throw std::runtime_error("Queue handover of '" + handle + "' is scheduled but has no resource to address.");
        }

        std::optional<ResourceKind> kind;
        VkImage image = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        uint32_t mipLevels = 1;
        uint32_t arrayLayers = 1;
        switch (pResource->GetResourceKind())
        {
            case ResourceKind::IMAGE:
            {
                const auto* pImage = static_cast<const IGraphImage*>(pResource);
                kind = ResourceKind::IMAGE;
                image = pImage->getImage();
                aspect = AspectForFormat(pImage->GetImageFormat());
                mipLevels = pImage->GetImageMipCount();
                arrayLayers = pImage->GetImageLayerCount();
                break;
            }
            case ResourceKind::ACCELERATION_STRUCTURE:
                // Its memory is its backing buffer's, so the handover is a buffer barrier on that buffer.
                kind = ResourceKind::ACCELERATION_STRUCTURE;
                buffer = static_cast<const IGraphAccelerationStructure*>(pResource)->GetBackingBuffer();
                break;
            case ResourceKind::BUFFER:
                kind = ResourceKind::BUFFER;
                buffer = static_cast<const IGraphBuffer*>(pResource)->buffer();
                break;
            case ResourceKind::SAMPLER:
                break;
        }
        if (!kind.has_value())
        {
            // Not "a sampler": the resource is something the barrier machinery does not recognise, and naming
            // the wrong kind in the message is how a reader chases the wrong thing.
            throw std::runtime_error("Queue handover of '" + handle +
                                     "' is scheduled, but the resource is neither an image, a buffer nor an "
                                     "acceleration structure.");
        }

        QueueTransferBarriers single;
        AppendReleaseTransfer(single, handle, *kind, image, buffer, aspect, mipLevels, arrayLayers,
                              m_resourceAccessStates[handle], srcQueueFamily, dstQueueFamily);
        // The release half of a handover is as much a part of "what ran" as the acquire, and it is derived on a
        // different path (`AppendReleaseTransfer` here, `DeriveBarrierBatch` for the acquire), so the observer has
        // to be told on this one too or a trace shows half of every handover (#166 review A1).
        if (pObserver != nullptr)
        {
            pObserver->OnUseBarriers(handle, UseBarriers{.barriers = single, .memory = std::nullopt});
        }
        transferBarriers.images.insert(transferBarriers.images.end(), single.images.begin(), single.images.end());
        // Appended one at a time rather than with a range `insert`: GCC 13's inlined range-insert copy trips
        // `-Warray-bounds` on this call site in Release (offset 80 out of [0, 80]) - a false positive, since the
        // source range is at most one barrier and the destination is a growing vector - and the single-element
        // append is also what the loop means (#192). The range is 0 or 1 elements, so this is not a bulk copy.
        for (const VkBufferMemoryBarrier2& barrier : single.buffers)
        {
            transferBarriers.buffers.push_back(barrier);
        }
    }

    if (transferBarriers.images.empty() && transferBarriers.buffers.empty()) return;

    VkDependencyInfo dependencyInfo = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependencyInfo.bufferMemoryBarrierCount = static_cast<uint32_t>(transferBarriers.buffers.size());
    dependencyInfo.pBufferMemoryBarriers = transferBarriers.buffers.empty() ? nullptr : transferBarriers.buffers.data();
    dependencyInfo.imageMemoryBarrierCount = static_cast<uint32_t>(transferBarriers.images.size());
    dependencyInfo.pImageMemoryBarriers = transferBarriers.images.empty() ? nullptr : transferBarriers.images.data();

    vkCmdPipelineBarrier2(cmdBuf, &dependencyInfo);
}

VkPipelineStageFlags2 RenderGraphBuilder::Impl::SupportedStages() const
{
    return m_services.device != nullptr ? m_services.device->EnabledPipelineStages() : ~VkPipelineStageFlags2{0};
}

uint32_t RenderGraphBuilder::Impl::GetQueueFamilyForType(QueueType type) const
{
    return GetQueueFamilyForQueueType(type, GetQueueFamilies());
}

RenderGraphQueueFamilies RenderGraphBuilder::Impl::GetQueueFamilies() const
{
    return RenderGraphQueueFamilies{
        .graphics = m_services.device->GetGraphicsQueueFamily(),
        .compute = m_services.device->GetComputeQueueFamily(),
        .transfer = m_services.device->GetTransferQueueFamily(),
        .transferQueueIndex = m_services.device->GetTransferQueueIndex(),
        .bAsyncTransferQueue = m_services.device->HasAsyncTransferQueue(),
        .bTransferQueueSupportsDepthStencilCopy =
            m_services.device->GetTransferQueueFamily() == m_services.device->GetGraphicsQueueFamily() ||
            m_services.device->IsMaintenance10Enabled(),
    };
}

void RenderGraphBuilder::Impl::EnsureMappingsReleased(const std::string& nodeName) const
{
    // Only aliased buffers can be host-mapped, and they are the reason the rule exists: the pointer
    // points into a block shared with other transients, so it must be released before the next node can
    // be bound to the same bytes. A Persistent or imported resource maps its own storage and is not this
    // rule's subject.
    //
    // Only the executing slot's copy can alias this execution's bytes; another slot's buffer belongs to
    // a different execution and cannot be overwritten by a later node of this one. Scanning the current
    // slot is also what keeps the node named in the error accurate.
    if (m_currentTransientSlot >= m_transientSlots.size()) return;
    for (const auto& [handle, pBuffer] : m_transientSlots[m_currentTransientSlot].buffers)
    {
        if (!pBuffer->IsMapped()) continue;
        throw std::runtime_error(
            "Node '" + nodeName + "' left graph-owned transient buffer '" + handle +
            "' mapped after its callback returned. A mapping is valid only for the node whose use declared the "
            "resource: the buffer's bytes are shared with other transients, and a later node may be bound to "
            "them. Unmap the resource before the callback returns.");
    }
}

/// The blocking form: records, submits, and waits for the GPU before returning. Kept as the
/// default so every existing caller keeps the contract it had. The overload below does not wait,
/// but the builder still runs one execution in flight, so calls serialise rather than overlap.
void RenderGraphBuilder::Impl::Execute()
{
    Execute(RenderGraphExecuteInfo{});
    WaitIdle();
}

namespace
{
/// A compiled graph rendered as the views the trace needs.
///
/// Takes the compiled nodes rather than including `CompiledRenderGraph.h` from the trace header: the record is about
/// names, queues and uses, and this is the one place that knows how to get them. Owns the use lists because
/// `TraceNodeView` holds spans into them, and reserves up front so no span is invalidated while building.
struct TraceViews
{
    /// Uses per compiled node, in compiled order.
    std::vector<std::vector<TraceUseView>> uses;
    /// One view per compiled node.
    std::vector<TraceNodeView> nodes;

    /// @param compiled The graph's compiled nodes.
    void Build(const std::vector<CompiledRenderGraphNode>& compiled)
    {
        uses.clear();
        nodes.clear();
        uses.resize(compiled.size());
        nodes.reserve(compiled.size());
        for (std::size_t i = 0; i < compiled.size(); ++i)
        {
            uses[i].reserve(compiled[i].resourceUses.size());
            for (const ResolvedResourceUse& use : compiled[i].resourceUses)
            {
                uses[i].push_back(TraceUseView{.handle = use.handle, .io = use.io});
            }
            nodes.push_back(TraceNodeView{.name = compiled[i].name,
                                          .queueType = compiled[i].queueType,
                                          .bAsync = compiled[i].async,
                                          .uses = std::span<const TraceUseView>(uses[i])});
        }
    }
};

/// @return True when `MUYO_RG_TRACE` is set to something other than empty or `0`.
///
/// Read once per process: this is a diagnostic switch, not a per-frame decision, and a `getenv` per execution would
/// be a measurable part of a quiet frame's cost.
bool TraceRequestedByEnvironment()
{
    static const bool s_requested = []()
    {
        const auto value = EnvironmentValue("MUYO_RG_TRACE");
        return value.has_value() && !value->empty() && !(value->size() == 1 && value->front() == '0');
    }();
    return s_requested;
}

/// Emit a trace as the `MUYO_RG_TRACE` variable asked for: `1` prints it, anything else is a file appended to.
///
/// NDJSON to a file rather than an array, so a long capture stays streamable and `tail -1` is a valid document. The
/// file is opened per execution and closed again: tracing is a diagnostic, and holding a handle open for the
/// process lifetime would make "did this run trace?" unanswerable from outside.
/// @param trace Trace to emit.
void EmitTraceToEnvironment(const RenderGraphTrace& trace)
{
    const auto value = EnvironmentValue("MUYO_RG_TRACE");
    if (!value.has_value() || value->empty())
    {
        return;
    }
    if (value->size() == 1 && value->front() == '1')
    {
        std::fputs(ToText(trace).c_str(), stdout);
        return;
    }

    std::ofstream out(*value, std::ios::app);
    if (!out)
    {
        std::cerr << "[WARNING]: MUYO_RG_TRACE=" << *value << " could not be opened; trace dropped" << std::endl;
        return;
    }
    out << ToJson(trace) << '\n';
}
}  // namespace

std::size_t RenderGraphBuilder::Impl::PollTimings()
{
    std::size_t delivered = 0;
    while (!m_pendingTimings.empty())
    {
        PendingTiming& pending = m_pendingTimings.front();
        if (!pending.bRead)
        {
            // A later execution may not overtake an earlier one: traces are delivered in submission order.
            if (!m_executor.IsSlotComplete(pending.slot)) break;
            ReadPendingTiming(pending);
        }

        RenderGraphTrace trace = pending.trace;
        ApplyTraceTimings(trace, pending.layout, pending.samples, pending.bCalibrated);
        if (m_timingSink)
        {
            m_timingSink(std::move(trace));
            ++delivered;
        }
        m_pendingTimings.pop_front();
    }
    return delivered;
}

void RenderGraphBuilder::Impl::ReadPendingTiming(PendingTiming& pending)
{
    pending.samples.assign(pending.layout.totalQueryCount, TraceTimestampSample{});
    if (pending.slot >= m_timingSlots.size())
    {
        pending.bRead = true;
        return;
    }

    TimingSlotState& slot = m_timingSlots[pending.slot];
    for (const TraceQueueTiming& queue : pending.layout.queues)
    {
        if (queue.validBits == 0 || queue.queryCount == 0) continue;
        TimestampQueryPool* pPool = nullptr;
        switch (queue.queueType)
        {
            case QueueType::COMPUTE:
                pPool = slot.computePool.get();
                break;
            case QueueType::COPY:
                pPool = slot.transferPool.get();
                break;
            default:
                pPool = slot.graphicsPool.get();
                break;
        }
        if (pPool == nullptr || pPool->GetQueryCount() != queue.queryCount)
        {
            // The pools no longer match the layout that recorded this execution; leave its samples
            // unavailable rather than reading a different execution's queries.
            continue;
        }

        std::vector<TimestampQueryResult> results(queue.queryCount);
        pPool->Read(results);
        for (std::size_t i = 0; i < results.size(); ++i)
        {
            pending.samples[static_cast<std::size_t>(queue.firstQuery) + i] =
                TraceTimestampSample{.ticks = results[i].ticks, .bAvailable = results[i].bAvailable};
        }
    }
    pending.bRead = true;
}

void RenderGraphBuilder::Impl::ReadPendingTimingForSlot(uint32_t slot)
{
    for (PendingTiming& pending : m_pendingTimings)
    {
        if (pending.slot == slot && !pending.bRead)
        {
            ReadPendingTiming(pending);
            return;
        }
    }
}

void RenderGraphBuilder::Impl::EnsureTimingPools(uint32_t slot, const TraceTimingLayout& layout, bool bTiming)
{
    if (m_timingSlots.size() <= slot) m_timingSlots.resize(slot + 1);
    TimingSlotState& state = m_timingSlots[slot];
    const auto ensurePool =
        [this, &layout, bTiming](std::unique_ptr<TimestampQueryPool>& pool, uint32_t& currentCount, QueueType queueType)
    {
        const uint32_t wanted = bTiming ? layout.QueryCountFor(queueType) : 0;
        if (pool != nullptr && currentCount == wanted) return;
        pool.reset();
        currentCount = 0;
        if (wanted == 0) return;
        pool = std::make_unique<TimestampQueryPool>(*m_services.device, wanted);
        currentCount = wanted;
    };
    ensurePool(state.graphicsPool, state.graphicsQueries, QueueType::GRAPHICS);
    ensurePool(state.computePool, state.computeQueries, QueueType::COMPUTE);
    ensurePool(state.transferPool, state.transferQueries, QueueType::COPY);
}

RenderGraph::TraceGraph RenderGraphBuilder::Impl::BuildPlanGraph() const
{
    // The same three pieces a trace starts from, and the same views helper: the difference between this and a trace is
    // that nothing has executed, so there are no barriers, no timeline values and no timings to record - only the plan.
    TraceViews views;
    views.Build(m_compiledGraph.GetNodes());
    return RenderGraph::ToGraph(
        RenderGraph::TracePlan(m_compiledGraph.GetExecutionPlan(), views.nodes, BuildTraceScope()));
}

std::string RenderGraphBuilder::Impl::ToMermaid() const
{
    const RenderGraph::TraceGraph graph = BuildPlanGraph();
    // Nothing compiled yet: an empty document rather than a valid-but-contentless one, so a caller writing this to a
    // file gets an empty file instead of a diagram that says nothing.
    if (graph.nodes.empty())
    {
        return {};
    }
    return RenderGraph::ToMermaid(graph);
}

std::string RenderGraphBuilder::Impl::ToDot() const
{
    const RenderGraph::TraceGraph graph = BuildPlanGraph();
    if (graph.nodes.empty())
    {
        return {};
    }
    return RenderGraph::ToDot(graph);
}

TraceScope RenderGraphBuilder::Impl::BuildTraceScope() const
{
    TraceScope scope;
    if (m_services.device == nullptr)
    {
        return scope;
    }

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(m_services.device->GetPhysicalDevice(), &properties);
    scope.deviceName = properties.deviceName;
    scope.graphicsFamily = m_services.device->GetGraphicsQueueFamily();
    scope.computeFamily = m_services.device->GetComputeQueueFamily();
    scope.transferFamily = m_services.device->GetTransferQueueFamily();
    scope.bDedicatedCompute = m_services.device->IsComputeQueueDedicated();
    scope.inFlightCount = m_executor.GetInFlightCount();
    // Device-level timestamp facts are recorded even in a structural trace; `bKnown` and `bCalibrated` stay
    // false so a reader cannot mistake "not measured" for "measured as zero". A structural trace only claims
    // a shared clock when one queue family serves both lanes; `ApplyTraceTimings` decides from a real
    // calibration sample when the families differ.
    const TimestampCapabilities& timestampCapabilities = m_services.device->GetTimestampCapabilities();
    scope.timestamps = TraceTimestamps{};
    scope.timestamps.validBitsGraphics = timestampCapabilities.validBitsGraphics;
    scope.timestamps.validBitsCompute = timestampCapabilities.validBitsCompute;
    scope.timestamps.validBitsTransfer = timestampCapabilities.validBitsTransfer;
    scope.timestamps.periodNs = timestampCapabilities.periodNs;
    // Structural trace: one clock domain only when every lane the graph can use is on the graphics family.
    // A calibrated timestamps sample decides for a distinct compute or transfer family at readback.
    scope.timestamps.bSharedDomain = !scope.bDedicatedCompute && scope.transferFamily == scope.graphicsFamily;
    return scope;
}

void RenderGraphBuilder::Impl::Execute(const RenderGraphExecuteInfo& info)
{
    m_resourceAccessStates.clear();
    m_imageSubresourceStates.clear();
    // An imported image whose caller stated its layout is already in that layout; without this seed the
    // first use would derive an `UNDEFINED` source and discard the content being imported. The stated layout
    // covers every subresource, so a first ranged use seeds its partitions from it.
    for (const auto& [handle, layout] : m_importedImageLayouts)
    {
        SeedImportedImageLayout(m_resourceAccessStates[handle], layout);
    }
    // An aliased transient's first use waits for the previous slot occupant's last use (#366). The seed is a
    // source scope only: the resource stays unseen with its own layout, so a fresh image still transitions
    // from UNDEFINED. Seeding it also sets the whole-image fallback: aliasing reuses whole-resource memory.
    for (const auto& [handle, source] : m_aliasHandoverSources)
    {
        SeedAliasHandover(m_resourceAccessStates[handle], source.stages, source.access);
    }

    const std::vector<CompiledRenderGraphNode>& nodes = m_compiledGraph.GetNodes();
    const RenderGraphExecutionPlan& plan = m_compiledGraph.GetExecutionPlan();

    // A trace is recorded when a structural sink, the environment switch or a timing sink asks for one. Timing
    // also needs the structural record because its asynchronous trace is that record with intervals filled
    // after readback. The environment variable is read once per process: it is a diagnostic switch, not a
    // per-frame decision.
    const bool bTraceToEnv = TraceRequestedByEnvironment();
    const TraceScope traceScope = BuildTraceScope();
    const TimestampCapabilities& timestampCapabilities = m_services.device->GetTimestampCapabilities();
    // Building the query layout is opt-in: with no timing sink and nothing pending there is no reason to walk
    // the plan for query positions on a quiet frame.
    const TraceTimingLayout timingLayout =
        m_timingSink != nullptr
            ? BuildTraceTimingLayout(plan, traceScope.graphicsFamily, traceScope.computeFamily,
                                     timestampCapabilities.validBitsGraphics, timestampCapabilities.validBitsCompute,
                                     traceScope.transferFamily, traceScope.timestamps.validBitsTransfer)
            : TraceTimingLayout{};
    const bool bTiming = m_timingSink != nullptr && timingLayout.HasTimedQueue();

    TraceRecorder recorder;
    TraceViews views;
    TraceRecorder* pRecorder = (m_traceSink || bTraceToEnv || bTiming) ? &recorder : nullptr;
    // Advanced for every execution, traced or not: the counter describes the builder's lifetime, not the trace's, so
    // that a consumer comparing two traces from one process can see that executions happened in between.
    const uint64_t execution = m_nextExecution++;
    if (pRecorder != nullptr)
    {
        views.Build(nodes);
        recorder.Begin(plan, views.nodes, traceScope, execution);
    }

    // Deliver any completed earlier executions before recording this one; this is a poll, never a wait.
    if (!m_pendingTimings.empty()) PollTimings();

    RenderGraphNodeContext context{.queueType = QueueType::GRAPHICS};
    // Nodes reach resources through the context, so it has to resolve the way the graph does - which
    // includes transients the graph owns and persistent resources it allocated itself.
    context.resolveResource = [this](const ResourceHandle& handle) { return ResolveResource(handle); };
    context.allocateRoot = [this](size_t size, size_t alignment) { return AllocateRoot(size, alignment); };
    // Each node's callback sees its own name and declared uses, so GetAccelerationStructureAddress can
    // reject a read whose ACCEL_STRUCTURE READ use the node did not declare, naming the node.
    const auto selectContextNode = [&context](const CompiledRenderGraphNode& node)
    {
        context.nodeName = node.name;
        context.hasResourceUse = [&node](const ResourceHandle& handle, ResourceUsage usage, ResourceIOType io)
        {
            return std::any_of(node.resourceUses.begin(), node.resourceUses.end(), [&](const ResolvedResourceUse& use)
                               { return use.handle == handle && use.usage == usage && use.io == io; });
        };
    };

    AttachmentWriteSet alreadyWritten;
    std::vector<VkRenderingAttachmentInfo> colorAttachments;
    std::vector<VkClearValue> clearValues;

    // An imported attachment may have been re-pointed since `Build` without a rebuild (#83), so its counts or
    // view type, and the range a use declared against them, may have changed. Checked before anything is
    // recorded, so the error still names the node and resource instead of reaching
    // `VUID-VkRenderingAttachmentInfo-imageView-12486` at `vkCmdBeginRendering` (#404).
    for (const CompiledRenderGraphNode& node : nodes)
    {
        // An imported handle may have been re-pointed to a different kind since Build without a
        // rebuild (#83): the compiled uses still declare the kind AddNode validated, and every
        // validator below resolves the handle through that declaration - a mismatched use would
        // inspect the wrong object or be skipped silently (#382). Name it before anything resolves.
        for (const ResolvedResourceUse& use : node.resourceUses)
        {
            if (!IsImportedResource(use.handle)) continue;
            const auto importedKind = m_importedResourceKinds.find(use.handle);
            if (importedKind == m_importedResourceKinds.end() || importedKind->second == use.kind) continue;
            throw std::runtime_error("Node '" + node.name + "' uses resource '" + use.handle + "' as " +
                                     ArticleForKind(use.kind) + NameOfKind(use.kind) +
                                     ", but the handle is "
                                     "imported as " +
                                     ArticleForKind(importedKind->second) + NameOfKind(importedKind->second) +
                                     "; ImportResource re-pointed it after the graph was compiled (#83), so "
                                     "re-point it back or rebuild the graph with Build().");
        }
        ValidateNodeAttachmentImageShapes(node.name, node.resourceUses);
        ValidateNodeAttachmentSampleSupport(node.name, node.resourceUses);
        // A re-pointed imported attachment may also report a different sample count; the compiled pipeline
        // and resolve pairing still assume the count Build() validated.
        ValidateNodeAttachmentSampleCounts(node.name, node.resourceUses, std::nullopt, node.attachmentSampleCount);
        ValidateNodeResolveAttachments(node.name, node.resourceUses, node.resolveAttachments, true);
        // An imported acceleration structure may have been re-pointed since Build without a rebuild (#83),
        // so re-check the handle, backing buffer and 256-byte-aligned device address before any barrier or
        // shader can use it (#399).
        ValidateNodeAccelerationStructures(node.name, node.resourceUses);
    }
    // Capture the structures this execution will read or write before any callback can re-point an import, so
    // the in-flight check and the slot record describe the structures this execution actually uses (#400).
    std::vector<AccelerationStructureExecutionUse> accelerationStructureUses = CollectAccelerationStructureUses(nodes);
    // Acquire the slot before any callback runs: a CPU node can allocate a root slice too, and the slice
    // must live in the arena of the execution that will read it. AcquireSlot waits for this slot's
    // previous execution, which is what makes resetting its cursor safe.
    RenderGraphExecutor::ExecutionSlot slot = m_executor.AcquireSlot(plan);
    // This slot's own previous execution has completed, but other slots may still be in flight. A rebuild or
    // refit (or a read racing one) of a structure an in-flight execution is using is rejected by name (#400).
    ValidateAccelerationStructureInFlightUses(slot.index, accelerationStructureUses);
    m_currentRootSlot = slot.index;
    // The execution's transient instances are the ones every callback, barrier and descriptor below must
    // see. Set before the first CPU node: a host-side callback can reach a transient too.
    m_currentTransientSlot = slot.index;
    if (m_rootArenas.size() <= slot.index) m_rootArenas.resize(slot.index + 1);
    m_rootArenas[slot.index].cursor = 0;
    const std::vector<VkCommandBuffer>& segmentCmdBuffers = slot.segmentCommandBuffers;

    // Seed the ownership acquire owed to the previous execution. A resource whose first use this execution
    // is in a different family from its last use last execution was released at that last use; the first
    // use here acquires it from the family that recorded the release. The image layout from the last
    // execution travels with it so the acquire barrier's old layout matches where the image actually is.
    // Transients are per in-flight slot, so their pending state is per slot; persistent and imported
    // resources are shared and have one pending entry.
    const auto seedPendingAcquires =
        [this](const std::unordered_map<ResourceHandle, PendingCrossExecutionAcquire>& pending)
    {
        for (const auto& [handle, acquire] : pending)
        {
            BarrierPriorState& state = m_resourceAccessStates[handle];
            state.pendingAcquireFamily = static_cast<int32_t>(acquire.producerFamily);
            state.bWholeImageFallback = true;
            if (acquire.bHasLayout)
            {
                state.bSeen = true;
                state.lastLayout = acquire.layout;
                state.lastIo = ResourceIOType::READ;
            }
        }
    };
    seedPendingAcquires(m_pendingCrossExecutionAcquire);
    if (slot.index < m_pendingTransientCrossExecution.size())
    {
        seedPendingAcquires(m_pendingTransientCrossExecution[slot.index]);
    }

    // AcquireSlot waited for this slot's previous execution. Read that execution's timing results before the
    // pools are reused or reset, then make the pools match the layout about to be recorded.
    if (!m_pendingTimings.empty()) ReadPendingTimingForSlot(slot.index);
    if (bTiming || !m_timingSlots.empty()) EnsureTimingPools(slot.index, timingLayout, bTiming);
    if (!m_pendingTimings.empty()) PollTimings();

    // Sample host/GPU clock alignment for this execution when timing is active. A failed sample leaves the
    // trace's `bCalibrated` false rather than failing the execution.
    TimestampCalibration calibration;
    const bool bCalibrated = bTiming && m_services.device->SampleCalibratedTimestamps(calibration);

    // ── CPU nodes run host-side, before any GPU segment is recorded. ──────────────────────────
    for (const std::size_t i : plan.cpuNodes)
    {
        const CompiledRenderGraphNode& rgn = nodes[i];
        context.queueType = rgn.queueType;
        selectContextNode(rgn);
        context.commandBuffer = VK_NULL_HANDLE;
        context.pipeline = VK_NULL_HANDLE;
        rgn.execute(context);
        EnsureMappingsReleased(rgn.name);
        // The transition itself lives in `ApplyHostWrites`, which is device-free and asserted. What remains here
        // is the one call, which nothing observes: pinning it needs an execution trace (#56), not another
        // extraction.
        ApplyHostWrites(rgn.resourceUses, m_resourceAccessStates, &m_imageSubresourceStates);
    }

    if (plan.IsEmpty()) return;

    // Imported resources and graph-owned transients are bound per execution, from this slot's descriptor
    // rings. AcquireSlot has waited for the slot, so ResetRing can recycle its rings; the acquisitions
    // write the ring regions of the host staging buffer, which the segment-start Upload then copies. Two
    // in-flight executions have disjoint ring slots, so neither overwrites the other's descriptors, a
    // caller can re-point an imported handle between executions without a Build (#83), and a transient's
    // descriptor names this execution's instance rather than slot 0's.
    std::vector<std::unordered_map<std::string, uint32_t>> executionHeapIndices(nodes.size());
    if (m_services.descriptorHeap != nullptr)
    {
        m_services.descriptorHeap->BeginExecution(slot.index);
        m_services.descriptorHeap->ResetRing(slot.index);
        for (size_t i = 0; i < nodes.size(); ++i)
        {
            // A node with no pipeline has no shader to read a descriptor index; acquiring one for it
            // would consume a ring slot for nothing.
            if (nodes[i].queueType == QueueType::CPU || nodes[i].pipeline == VK_NULL_HANDLE) continue;
            for (const ResolvedResourceUse& use : nodes[i].resourceUses)
            {
                if (!IsPerExecutionResource(use.handle)) continue;
                const IGraphResource* pResource = ResolveResource(use.handle);
                if (pResource == nullptr) continue;
                // ImportResource may re-point a handle between executions without a Build (#83). Validate the
                // re-pointed buffer's usage and range here, before GetBufferDeviceAddress names the address
                // of a buffer the device was not created to address.
                if (IsImportedResource(use.handle) && IsHeapBufferUsage(use.usage) &&
                    pResource->GetResourceKind() == ResourceKind::BUFFER)
                {
                    const auto* pBuffer = static_cast<const IGraphBuffer*>(pResource);
                    ValidateHeapBufferUse(nodes[i].name, use.handle, use, pBuffer->GetSize(), pBuffer->GetBufferUsage(),
                                          true);
                }
                const std::optional<HeapDescriptorSpec> spec = DescribeHeapDescriptor(use, pResource);
                if (!spec.has_value()) continue;
                StoreHeapIndex(executionHeapIndices[i], use, pResource, AcquireHeapDescriptor(*spec, true).index);
            }
        }
    }

    // Queue segments and cross-queue transfers were derived from the compiled graph at Build().
    const std::vector<RenderGraphQueueSegment>& segments = plan.segments;
    const std::vector<RenderGraphQueueTransfer>& transfers = plan.transfers;
    const std::vector<RenderGraphCrossExecutionTransfer>& crossExecution = plan.crossExecution;
    const auto isTransientResource = [this](const ResourceHandle& handle)
    {
        if (m_importedResources.find(handle) != m_importedResources.end()) return false;
        const auto desc = m_resourceDescRegistry.find(handle);
        if (desc == m_resourceDescRegistry.end()) return false;
        return std::visit([](const auto& d) { return d.lifetime == ResourceLifetime::Transient; }, desc->second);
    };

    // ── Record each segment into its own command buffer. ───────────────────────────────────────
    // The executor owns the command buffers: it can only recycle one once that slot's fence has
    // signalled, which is what makes recording into a slot safe while earlier executions are still
    // in flight. Acquiring blocks while every slot is busy, bounding how far the CPU runs ahead.
    for (size_t s = 0; s < segments.size(); ++s)
    {
        const uint32_t queueFamily = GetQueueFamilyForType(segments[s].queueType);
        VkCommandBuffer cmdBuf = segmentCmdBuffers[s];

        VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VK_ASSERT(vkBeginCommandBuffer(cmdBuf, &beginInfo));

        // Timestamp queries for this segment. The whole segment's query range is reset outside any render
        // pass, before the first command, after the slot's previous execution completed and was read. Each
        // segment owns a disjoint range of its queue's pool, so a later segment never clears an earlier
        // segment's results.
        const TraceSegmentTiming* pSegmentTiming = bTiming ? timingLayout.FindSegment(s) : nullptr;
        TimestampQueryPool* pTimestampPool = nullptr;
        if (pSegmentTiming != nullptr && m_timingSlots.size() > slot.index)
        {
            TimingSlotState& timingSlot = m_timingSlots[slot.index];
            switch (segments[s].queueType)
            {
                case QueueType::COMPUTE:
                    pTimestampPool = timingSlot.computePool.get();
                    break;
                case QueueType::COPY:
                    pTimestampPool = timingSlot.transferPool.get();
                    break;
                default:
                    pTimestampPool = timingSlot.graphicsPool.get();
                    break;
            }
            if (pTimestampPool != nullptr)
            {
                pTimestampPool->Reset(cmdBuf, pSegmentTiming->beginQuery,
                                      pSegmentTiming->endQuery - pSegmentTiming->beginQuery + 1);
                pTimestampPool->WriteTimestamp(cmdBuf, pSegmentTiming->beginQuery, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
            }
        }

        // Heap descriptors were written into the service's host staging buffer at Build(). Copy them into
        // the device heaps and bind both heaps once, before this segment records any node. The upload is
        // a vkCmdCopyBuffer and is therefore illegal inside a render pass; a graphics node's callback
        // runs inside BeginRendering, so the graph cannot leave this to the callback. Binding once per
        // command buffer is also what the design requires (DescriptorHeap-Bindless-Design.md §9).
        bool bSegmentUsesHeap = false;
        for (size_t i = segments[s].begin; i < segments[s].end && !bSegmentUsesHeap; ++i)
        {
            bSegmentUsesHeap = nodes[i].queueType != QueueType::CPU;
        }
        // A graph whose GPU nodes have no shaders (a present-only or copy-only frame) needs no heap:
        // the service is null on a heap-less device and there is nothing acquired to upload. A node
        // with shaders would have been rejected at Build on such a device.
        if (bSegmentUsesHeap && m_services.descriptorHeap != nullptr)
        {
            m_services.descriptorHeap->Upload(cmdBuf);
        }

        // Before anything is recorded for this segment: a release barrier is emitted here, before the first node,
        // and it belongs to this segment just as much as the per-node barriers do.
        if (pRecorder != nullptr)
        {
            pRecorder->BeginSegment(s);
        }

        // Mark resources handed over from another queue; RecordBarriers emits the acquire barrier.
        for (const auto& transfer : transfers)
        {
            if (transfer.consumer == s)
            {
                RecordQueueTransferBarriers(cmdBuf, transfer.producerFamily, transfer.consumerFamily, true,
                                            {transfer.handle});
            }
        }

        for (size_t i = segments[s].begin; i < segments[s].end; ++i)
        {
            const auto& rgn = nodes[i];
            // Segments contain GPU nodes only (see RebuildExecutionPlan); guard anyway so a CPU node
            // can never be recorded as GPU work.
            if (rgn.queueType == QueueType::CPU) continue;
            context.queueType = rgn.queueType;
            selectContextNode(rgn);
            context.commandBuffer = cmdBuf;
            context.pipeline = rgn.pipeline;
            context.descriptorHeap = m_services.descriptorHeap;
            context.getHeapIndex = [&rgn, &executionHeapIndices, i](
                                       const ResourceHandle& handle, ResourceUsage usage,
                                       std::optional<ImageSubresourceRange> imageRange) -> std::optional<uint32_t>
            {
                const std::string key = HeapIndexKey(handle, usage, imageRange);
                if (const auto it = rgn.heapIndices.find(key); it != rgn.heapIndices.end()) return it->second;
                const auto it = executionHeapIndices[i].find(key);
                if (it == executionHeapIndices[i].end()) return std::nullopt;
                return it->second;
            };
            context.maxPushDataSize =
                m_services.descriptorHeap != nullptr ? m_services.descriptorHeap->GetProperties().maxPushDataSize : 0;
            context.bindingPoint = rgn.bindingPoint;

            // Bracket the node so a validation tool attributes the commands and anything it reports to this node
            // rather than to the segment's command buffer, which several nodes share (#134). The graph emits the
            // Vulkan label only; a capture-tool marker is host policy and is not the graph's to emit (#272).
            CommandBufferLabel nodeMarker(m_vkDevice, cmdBuf, rgn.name, m_services.captureMarker);

            // 1. Barrier batch: transition all resources used by this node. The observer is how the trace learns
            // which resource each barrier belongs to, since the batch itself carries only handles.
            if (pRecorder != nullptr)
            {
                pRecorder->BeginSegment(s);
            }
            RecordBarriers(cmdBuf, rgn.resourceUses, queueFamily, pRecorder);

            // 1b. Per-node timestamp begin: after this node's barrier batch and before its render pass or
            // work, outside any render pass instance.
            const std::size_t nodeOffset = i - segments[s].begin;
            const bool bTimestampedNode = pTimestampPool != nullptr && pSegmentTiming != nullptr &&
                                          nodeOffset < pSegmentTiming->nodeQueries.size();
            if (bTimestampedNode)
            {
                pTimestampPool->WriteTimestamp(cmdBuf, pSegmentTiming->nodeQueries[nodeOffset].first,
                                               VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
            }

            // 2. Auto render pass wrap for graphics nodes.
            bool rendering = false;
            if (rgn.queueType == QueueType::GRAPHICS)
            {
                rendering = BeginRendering(cmdBuf, rgn, context, alreadyWritten, colorAttachments, clearValues);
            }

            // 3. Bind the pipeline. The heaps were bound at the start of the segment.
            if (rgn.pipeline != VK_NULL_HANDLE)
            {
                vkCmdBindPipeline(cmdBuf, rgn.bindingPoint, rgn.pipeline);
            }

            // 4. User GPU work.
            context.pushedRanges.clear();
            rgn.execute(context);
            for (const VkPushConstantRange& range : rgn.heapPushRanges)
            {
                const uint32_t end = range.offset + range.size;
                const bool covered =
                    std::any_of(context.pushedRanges.begin(), context.pushedRanges.end(), [&](const auto& pushed)
                                { return pushed.first <= range.offset && pushed.second >= end; });
                if (!covered)
                {
                    throw std::runtime_error("Node '" + rgn.name + "' has a heap push-constant range [" +
                                             std::to_string(range.offset) + ", " + std::to_string(end) +
                                             ") not covered by PushData");
                }
            }

            // 4b. Ray tracing nodes issue the trace automatically; the SBT is graph-managed.
            if (rgn.isRayTracing && rgn.pipeline != VK_NULL_HANDLE && rgn.traceExtent.width > 0)
            {
                const VkStridedDeviceAddressRegionKHR callable{0, 0, 0};
                VkExt::vkCmdTraceRaysKHR(cmdBuf, &rgn.sbtRegions[0], &rgn.sbtRegions[1], &rgn.sbtRegions[2], &callable,
                                         rgn.traceExtent.width, rgn.traceExtent.height, 1);
            }

            // 5. End auto render pass.
            if (rendering)
            {
                vkCmdEndRendering(cmdBuf);
            }

            // 5b. A present target leaves the node in COLOR_ATTACHMENT_OPTIMAL; the transition to
            // PRESENT_SRC is after the render pass, because the presentation engine - its consumer - is
            // not a node, so no consumer's barrier can do it.
            RecordPresentTransition(cmdBuf, rgn.resourceUses);

            // 5c. Per-node timestamp end: after the render pass is closed and any present transition is
            // recorded, still outside a render pass instance.
            if (bTimestampedNode)
            {
                pTimestampPool->WriteTimestamp(cmdBuf, pSegmentTiming->nodeQueries[nodeOffset].second,
                                               VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
            }

            // 6. Mapping lifetime: the callback's host mapping must not outlive the node. Checked after
            // the render pass is closed, so the throw (a programmer error) cannot leave one open.
            EnsureMappingsReleased(rgn.name);
        }

        // Release ownership of resources consumed by a later queue.
        for (const auto& transfer : transfers)
        {
            if (transfer.producer == s)
            {
                RecordQueueTransferBarriers(cmdBuf, transfer.producerFamily, transfer.consumerFamily, false,
                                            {transfer.handle}, pRecorder);
            }
        }

        // Release ownership of resources whose next user is in another family at the *next execution*. The
        // release is recorded where the resource was last used, so it is in the owning queue's command
        // buffer and scope; the next execution's first use acquires it.
        for (const auto& transfer : crossExecution)
        {
            if (transfer.lastSegment == s)
            {
                RecordQueueTransferBarriers(cmdBuf, transfer.lastFamily, transfer.firstFamily, false, {transfer.handle},
                                            pRecorder);
            }
        }

        if (pTimestampPool != nullptr && pSegmentTiming != nullptr)
        {
            pTimestampPool->WriteTimestamp(cmdBuf, pSegmentTiming->endQuery, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
        }

        VK_ASSERT(vkEndCommandBuffer(cmdBuf));
    }

    // Hand the cross-execution route to the next execution. Only resources whose first and last uses are
    // different families are listed; a single-family graph leaves both maps empty and records nothing.
    std::unordered_map<ResourceHandle, PendingCrossExecutionAcquire> nextPersistent;
    std::unordered_map<ResourceHandle, PendingCrossExecutionAcquire> nextTransient;
    for (const RenderGraphCrossExecutionTransfer& transfer : crossExecution)
    {
        PendingCrossExecutionAcquire acquire;
        acquire.producerFamily = transfer.lastFamily;
        acquire.consumerFamily = transfer.firstFamily;
        const IGraphResource* pResource = ResolveResource(transfer.handle);
        acquire.bHasLayout = pResource != nullptr && pResource->GetResourceKind() == ResourceKind::IMAGE;
        const auto stateIt = m_resourceAccessStates.find(transfer.handle);
        if (acquire.bHasLayout && stateIt != m_resourceAccessStates.end() && stateIt->second.bSeen)
        {
            acquire.layout = stateIt->second.lastLayout;
        }
        if (isTransientResource(transfer.handle))
        {
            nextTransient[transfer.handle] = acquire;
        }
        else
        {
            nextPersistent[transfer.handle] = acquire;
        }
    }
    m_pendingCrossExecutionAcquire = std::move(nextPersistent);
    if (m_pendingTransientCrossExecution.size() <= slot.index) m_pendingTransientCrossExecution.resize(slot.index + 1);
    m_pendingTransientCrossExecution[slot.index] = std::move(nextTransient);

    // ── Submit through the executor, which owns the handover semaphores and the waiting. ───────
    // The slot now owns this execution's structures until its timeline completes; replace its previous entry.
    RecordAccelerationStructureInFlightUses(slot.index, std::move(accelerationStructureUses));
    m_executor.Submit(plan, slot, info, pRecorder);

    if (bTiming)
    {
        PendingTiming pending;
        pending.execution = execution;
        pending.slot = slot.index;
        pending.trace = recorder.GetTrace();
        pending.layout = timingLayout;
        pending.samples.assign(timingLayout.totalQueryCount, TraceTimestampSample{});
        pending.bCalibrated = bCalibrated;
        m_pendingTimings.push_back(std::move(pending));
    }

    if (pRecorder != nullptr)
    {
        if (m_traceSink)
        {
            m_traceSink(recorder.GetTrace());
        }
        if (bTraceToEnv)
        {
            EmitTraceToEnvironment(recorder.GetTrace());
        }
    }
}

std::vector<std::string> RenderGraphBuilder::Impl::GetExecutionOrder() const
{
    return m_dependencyGraph.TopologicalSort();
}

}  // namespace Muyo::RenderGraph
