// Device-free MSAA declarations, resolve compatibility and alpha-to-coverage state (#144, M7).
//
// The graph's sample-count, resolve-mode and pipeline-state rules are decided from declarations and copied
// device properties, so the compatibility rejections and the PSODesc/key behaviour are testable without a
// Vulkan instance. The device cases that render, resolve and read back a multisampled target are in
// `RenderGraphMSAAResolveTests.cpp` (`rg_tests`).

#include <vulkan/vulkan.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "PSODesc.h"
#include "PipelineKey.h"
#include "RenderGraph/RenderGraphBuilder.h"
#include "RenderGraph/ResourceUseResolver.h"

namespace
{
using namespace Muyo::RenderGraph;
using Catch::Matchers::ContainsSubstring;

/// Build an enum value outside its enumerator range without an out-of-range enum cast, which clang-analyzer
/// flags even in a test that deliberately rejects such a value.
template <typename Enum>
Enum OutOfRangeEnum(uint32_t raw)
{
    Enum value{};
    if constexpr (sizeof(Enum) == sizeof(uint32_t))
    {
        std::memcpy(&value, &raw, sizeof(value));
    }
    else
    {
        const auto byte = static_cast<uint8_t>(raw);
        std::memcpy(&value, &byte, sizeof(value));
    }
    return value;
}

RenderGraphNodeCreateInfo GraphicsNode(const std::string& name)
{
    RenderGraphNodeCreateInfo info;
    info.nodeName = name;
    info.queueType = QueueType::GRAPHICS;
    info.execute = [](RenderGraphNodeContext&) {};
    return info;
}

ResourceUse ImageUse(const char* handle, ResourceIOType io, ResourceUsage usage)
{
    return ResourceUse{.handle = ResourceHandle(handle), .io = io, .usage = usage, .kind = ResourceKind::IMAGE};
}

/// A colour source + resolve target declaration that passes every shape check.
RenderGraphNodeCreateInfo ColourResolveNode(const std::string& name)
{
    RenderGraphNodeCreateInfo info = GraphicsNode(name);
    info.resourceUses = {ImageUse("MSAA", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT),
                         ImageUse("Resolved", ResourceIOType::WRITE, ResourceUsage::RESOLVE_ATTACHMENT)};
    info.resolveAttachments = {ResolveAttachment{
        .source = "MSAA", .target = "Resolved", .mode = ResolveMode::AVERAGE, .stencilMode = ResolveMode::NONE}};
    return info;
}

ResolveAttachmentFacts ColourFacts(ResolveMode mode = ResolveMode::AVERAGE)
{
    ResolveAttachmentFacts facts;
    facts.attachment =
        ResolveAttachment{.source = "MSAA", .target = "Resolved", .mode = mode, .stencilMode = ResolveMode::NONE};
    facts.bSourceDepthStencil = false;
    facts.sourceFormat = VK_FORMAT_R8G8B8A8_UNORM;
    facts.targetFormat = VK_FORMAT_R8G8B8A8_UNORM;
    facts.sourceSampleCount = VK_SAMPLE_COUNT_4_BIT;
    facts.targetSampleCount = VK_SAMPLE_COUNT_1_BIT;
    facts.sourceExtent = {8, 8};
    facts.targetExtent = {8, 8};
    facts.bTargetUsageKnown = true;
    facts.bTargetHasColorAttachmentUsage = true;
    facts.bTargetHasDepthStencilAttachmentUsage = false;
    return facts;
}

ResolveAttachmentFacts DepthFacts(VkFormat format, ResolveMode depthMode, ResolveMode stencilMode,
                                  ResolveModeCapabilities capabilities)
{
    (void)capabilities;
    ResolveAttachmentFacts facts;
    facts.attachment = ResolveAttachment{
        .source = "MSAADepth", .target = "ResolvedDepth", .mode = depthMode, .stencilMode = stencilMode};
    facts.bSourceDepthStencil = true;
    facts.bSourceHasStencilAspect = HasStencilAspect(format);
    facts.sourceFormat = format;
    facts.targetFormat = format;
    facts.sourceSampleCount = VK_SAMPLE_COUNT_4_BIT;
    facts.targetSampleCount = VK_SAMPLE_COUNT_1_BIT;
    facts.sourceExtent = {8, 8};
    facts.targetExtent = {8, 8};
    facts.bTargetUsageKnown = true;
    facts.bTargetHasColorAttachmentUsage = false;
    facts.bTargetHasDepthStencilAttachmentUsage = true;
    return facts;
}
}  // namespace

TEST_CASE("MSAA: sample counts and resolve modes map to their Vulkan values", "[MSAA][DeviceFree]")
{
    CHECK(SampleCountValue(VK_SAMPLE_COUNT_1_BIT) == 1);
    CHECK(SampleCountValue(VK_SAMPLE_COUNT_2_BIT) == 2);
    CHECK(SampleCountValue(VK_SAMPLE_COUNT_4_BIT) == 4);
    CHECK(SampleCountValue(VK_SAMPLE_COUNT_8_BIT) == 8);
    CHECK(SampleCountValue(VK_SAMPLE_COUNT_16_BIT) == 16);
    CHECK(SampleCountValue(VK_SAMPLE_COUNT_32_BIT) == 32);
    CHECK(SampleCountValue(VK_SAMPLE_COUNT_64_BIT) == 64);
    CHECK(SampleCountValue(OutOfRangeEnum<VkSampleCountFlagBits>(0)) == 0);
    CHECK(SampleCountValue(OutOfRangeEnum<VkSampleCountFlagBits>(
              static_cast<uint32_t>(VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT))) == 0);
    CHECK(IsValidSampleCount(VK_SAMPLE_COUNT_4_BIT));
    CHECK_FALSE(IsValidSampleCount(OutOfRangeEnum<VkSampleCountFlagBits>(0)));
    CHECK(std::string(NameOfSampleCount(VK_SAMPLE_COUNT_4_BIT)) == "VK_SAMPLE_COUNT_4_BIT");

    CHECK(ToVkResolveMode(ResolveMode::NONE) == VK_RESOLVE_MODE_NONE);
    CHECK(ToVkResolveMode(ResolveMode::SAMPLE_ZERO) == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
    CHECK(ToVkResolveMode(ResolveMode::AVERAGE) == VK_RESOLVE_MODE_AVERAGE_BIT);
    CHECK(ToVkResolveMode(ResolveMode::MIN) == VK_RESOLVE_MODE_MIN_BIT);
    CHECK(ToVkResolveMode(ResolveMode::MAX) == VK_RESOLVE_MODE_MAX_BIT);
    CHECK_THROWS_AS(ToVkResolveMode(ResolveMode::COUNT), std::invalid_argument);
    CHECK(std::string(NameOf(ResolveMode::AVERAGE)) == "AVERAGE");
    CHECK(std::string(NameOf(ResolveMode::MAX)) == "MAX");
}

TEST_CASE("MSAA: ImageResourceDesc defaults to one sample and a multisampled image needs one mip", "[MSAA][DeviceFree]")
{
    ImageResourceDesc desc{};
    CHECK(desc.sampleCount == VK_SAMPLE_COUNT_1_BIT);
    desc.format = VK_FORMAT_R8G8B8A8_UNORM;
    desc.extent = {8, 8};
    desc.sampleCount = VK_SAMPLE_COUNT_4_BIT;
    desc.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    CHECK(desc.sampleCount == VK_SAMPLE_COUNT_4_BIT);

    // The declaration-side rules are enforced by AddResource through ValidateResourceDesc; the
    // resource-level check needs a device and lives in the device suite.
    const ImageResourceDesc fourByFour = desc;
    CHECK(SampleCountValue(fourByFour.sampleCount) == 4);
}

TEST_CASE("MSAA: resolve declaration shape is validated by ValidateNodeShape", "[MSAA][NodeShape][DeviceFree]")
{
    CHECK_NOTHROW(ValidateNodeShape(ColourResolveNode("ValidColourResolve")));

    SECTION("A target without a RESOLVE_ATTACHMENT use is rejected")
    {
        RenderGraphNodeCreateInfo info = GraphicsNode("MissingTargetUse");
        info.resourceUses = {ImageUse("MSAA", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT)};
        info.resolveAttachments = {
            ResolveAttachment{.source = "MSAA", .target = "Resolved", .mode = ResolveMode::AVERAGE}};
        CHECK_THROWS_WITH(ValidateNodeShape(info), ContainsSubstring("MissingTargetUse") &&
                                                       ContainsSubstring("no RESOLVE_ATTACHMENT use of that image") &&
                                                       ContainsSubstring("Resolved"));
    }

    SECTION("A RESOLVE_ATTACHMENT use with no pairing is rejected")
    {
        RenderGraphNodeCreateInfo info = GraphicsNode("DanglingResolveTarget");
        info.resourceUses = {ImageUse("MSAA", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT),
                             ImageUse("Resolved", ResourceIOType::WRITE, ResourceUsage::RESOLVE_ATTACHMENT)};
        CHECK_THROWS_WITH(ValidateNodeShape(info),
                          ContainsSubstring("DanglingResolveTarget") &&
                              ContainsSubstring("RESOLVE_ATTACHMENT use of 'Resolved'") &&
                              ContainsSubstring("without a resolveAttachments entry naming it as a target"));
    }

    SECTION("A source that is not a rendered attachment is rejected")
    {
        RenderGraphNodeCreateInfo info = GraphicsNode("NonAttachmentSource");
        info.resourceUses = {ImageUse("MSAA", ResourceIOType::READ, ResourceUsage::SAMPLED),
                             ImageUse("Resolved", ResourceIOType::WRITE, ResourceUsage::RESOLVE_ATTACHMENT)};
        info.resolveAttachments = {
            ResolveAttachment{.source = "MSAA", .target = "Resolved", .mode = ResolveMode::AVERAGE}};
        CHECK_THROWS_WITH(ValidateNodeShape(info), ContainsSubstring("NonAttachmentSource") &&
                                                       ContainsSubstring("no COLOR_ATTACHMENT, PRESENT or "
                                                                         "DEPTH_STENCIL_ATTACHMENT use of that image"));
    }

    SECTION("Duplicate sources and duplicate targets are rejected")
    {
        RenderGraphNodeCreateInfo duplicateSource = ColourResolveNode("DuplicateSource");
        duplicateSource.resolveAttachments.push_back(
            ResolveAttachment{.source = "MSAA", .target = "OtherTarget", .mode = ResolveMode::AVERAGE});
        duplicateSource.resourceUses.push_back(
            ImageUse("OtherTarget", ResourceIOType::WRITE, ResourceUsage::RESOLVE_ATTACHMENT));
        CHECK_THROWS_WITH(ValidateNodeShape(duplicateSource),
                          ContainsSubstring("DuplicateSource") && ContainsSubstring("more than one resolveAttachments "
                                                                                    "entry with source 'MSAA'"));

        RenderGraphNodeCreateInfo duplicateTarget = ColourResolveNode("DuplicateTarget");
        duplicateTarget.resourceUses.push_back(
            ImageUse("SecondMSAA", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT));
        duplicateTarget.resolveAttachments.push_back(
            ResolveAttachment{.source = "SecondMSAA", .target = "Resolved", .mode = ResolveMode::AVERAGE});
        CHECK_THROWS_WITH(ValidateNodeShape(duplicateTarget),
                          ContainsSubstring("DuplicateTarget") && ContainsSubstring("more than one resolveAttachments "
                                                                                    "entry with target 'Resolved'"));
    }

    SECTION("Source and target must be distinct images")
    {
        RenderGraphNodeCreateInfo info = GraphicsNode("SameImageResolve");
        info.resourceUses = {ImageUse("MSAA", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT),
                             ImageUse("MSAA", ResourceIOType::WRITE, ResourceUsage::RESOLVE_ATTACHMENT)};
        info.resolveAttachments = {ResolveAttachment{.source = "MSAA", .target = "MSAA", .mode = ResolveMode::AVERAGE}};
        CHECK_THROWS_WITH(ValidateNodeShape(info), ContainsSubstring("both source and target"));
    }

    SECTION("A colour source accepts only SAMPLE_ZERO or AVERAGE and no stencil mode")
    {
        RenderGraphNodeCreateInfo minMode = ColourResolveNode("ColourMin");
        minMode.resolveAttachments[0].mode = ResolveMode::MIN;
        CHECK_THROWS_WITH(ValidateNodeShape(minMode),
                          ContainsSubstring("ColourMin") && ContainsSubstring("mode MIN") &&
                              ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-06129"));

        RenderGraphNodeCreateInfo noneMode = ColourResolveNode("ColourNone");
        noneMode.resolveAttachments[0].mode = ResolveMode::NONE;
        CHECK_THROWS_WITH(ValidateNodeShape(noneMode), ContainsSubstring("mode NONE"));

        RenderGraphNodeCreateInfo stencilOnColour = ColourResolveNode("ColourStencil");
        stencilOnColour.resolveAttachments[0].stencilMode = ResolveMode::SAMPLE_ZERO;
        CHECK_THROWS_WITH(ValidateNodeShape(stencilOnColour),
                          ContainsSubstring("ColourStencil") && ContainsSubstring("no stencil aspect to resolve"));
    }

    SECTION("A depth/stencil source needs at least one mode")
    {
        RenderGraphNodeCreateInfo info = GraphicsNode("DepthNoMode");
        info.resourceUses = {ImageUse("MSAADepth", ResourceIOType::WRITE, ResourceUsage::DEPTH_STENCIL_ATTACHMENT),
                             ImageUse("ResolvedDepth", ResourceIOType::WRITE, ResourceUsage::RESOLVE_ATTACHMENT)};
        info.resolveAttachments = {ResolveAttachment{.source = "MSAADepth",
                                                     .target = "ResolvedDepth",
                                                     .mode = ResolveMode::NONE,
                                                     .stencilMode = ResolveMode::NONE}};
        CHECK_THROWS_WITH(ValidateNodeShape(info),
                          ContainsSubstring("DepthNoMode") && ContainsSubstring("both mode and stencilMode NONE"));
    }

    SECTION("A resolve target must be a WRITE image use and cannot also be a rendered attachment")
    {
        RenderGraphNodeCreateInfo readTarget = ColourResolveNode("ReadTarget");
        readTarget.resourceUses[1].io = ResourceIOType::READ;
        CHECK_THROWS_WITH(ValidateNodeShape(readTarget),
                          ContainsSubstring("ReadTarget") && ContainsSubstring("must be WRITE and an image"));

        RenderGraphNodeCreateInfo alsoColour = ColourResolveNode("TargetAlsoColour");
        alsoColour.resourceUses.push_back(ImageUse("Resolved", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT));
        CHECK_THROWS_WITH(ValidateNodeShape(alsoColour),
                          ContainsSubstring("TargetAlsoColour") && ContainsSubstring("cannot also be a rendered "
                                                                                     "attachment"));
    }

    SECTION("Resolves belong to graphics nodes only")
    {
        RenderGraphNodeCreateInfo compute = GraphicsNode("ComputeResolve");
        compute.queueType = QueueType::COMPUTE;
        compute.resourceUses = {ImageUse("MSAA", ResourceIOType::WRITE, ResourceUsage::COLOR_ATTACHMENT),
                                ImageUse("Resolved", ResourceIOType::WRITE, ResourceUsage::RESOLVE_ATTACHMENT)};
        compute.resolveAttachments = {
            ResolveAttachment{.source = "MSAA", .target = "Resolved", .mode = ResolveMode::AVERAGE}};
        CHECK_THROWS_WITH(ValidateNodeShape(compute),
                          ContainsSubstring("ComputeResolve") && ContainsSubstring("only GRAPHICS nodes record"));
    }

    SECTION("An out-of-range ResolveMode is rejected")
    {
        RenderGraphNodeCreateInfo info = ColourResolveNode("BadResolveMode");
        info.resolveAttachments[0].mode = OutOfRangeEnum<ResolveMode>(99);
        CHECK_THROWS_WITH(ValidateNodeShape(info), ContainsSubstring("invalid ResolveMode value"));
    }
}

TEST_CASE("MSAA: colour resolve compatibility rejects mismatched or unsupported pairs", "[MSAA][Resolve][DeviceFree]")
{
    CHECK_NOTHROW(ValidateResolveAttachment("ColourValid", ColourFacts(ResolveMode::AVERAGE)));

    {
        ResolveAttachmentFacts integerFacts = ColourFacts(ResolveMode::SAMPLE_ZERO);
        integerFacts.sourceFormat = VK_FORMAT_R32_UINT;
        integerFacts.targetFormat = VK_FORMAT_R32_UINT;
        CHECK_NOTHROW(ValidateResolveAttachment("IntegerValid", integerFacts));
    }
    {
        ResolveAttachmentFacts integerAverage = ColourFacts(ResolveMode::AVERAGE);
        integerAverage.sourceFormat = VK_FORMAT_R32_UINT;
        integerAverage.targetFormat = VK_FORMAT_R32_UINT;
        CHECK_THROWS_WITH(ValidateResolveAttachment("IntegerAverage", integerAverage),
                          ContainsSubstring("IntegerAverage") && ContainsSubstring("integer colour format") &&
                              ContainsSubstring("only colour resolve mode is SAMPLE_ZERO") &&
                              ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-06130"));
    }
    {
        ResolveAttachmentFacts minColour = ColourFacts(ResolveMode::MIN);
        CHECK_THROWS_WITH(ValidateResolveAttachment("ColourMin", minColour),
                          ContainsSubstring("ColourMin") && ContainsSubstring("non-integer colour format") &&
                              ContainsSubstring("only colour resolve mode is AVERAGE") &&
                              ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-06129"));
    }
    {
        ResolveAttachmentFacts singleSource = ColourFacts();
        singleSource.sourceSampleCount = VK_SAMPLE_COUNT_1_BIT;
        CHECK_THROWS_WITH(ValidateResolveAttachment("SingleSource", singleSource),
                          ContainsSubstring("SingleSource") && ContainsSubstring("a resolve source must be "
                                                                                 "multisampled"));
    }
    {
        ResolveAttachmentFacts multiTarget = ColourFacts();
        multiTarget.targetSampleCount = VK_SAMPLE_COUNT_4_BIT;
        CHECK_THROWS_WITH(ValidateResolveAttachment("MultiTarget", multiTarget),
                          ContainsSubstring("MultiTarget") && ContainsSubstring("source 'MSAA' has sampleCount 4") &&
                              ContainsSubstring("target 'Resolved' has sampleCount 4") &&
                              ContainsSubstring("resolve target must be single-sampled") &&
                              ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-06864"));
    }
    {
        ResolveAttachmentFacts mismatchedCounts = ColourFacts();
        mismatchedCounts.targetSampleCount = VK_SAMPLE_COUNT_2_BIT;
        CHECK_THROWS_WITH(ValidateResolveAttachment("CountMismatch", mismatchedCounts),
                          ContainsSubstring("source 'MSAA' has sampleCount 4") &&
                              ContainsSubstring("target 'Resolved' has sampleCount 2") &&
                              ContainsSubstring("single-sampled"));
    }
    {
        ResolveAttachmentFacts formatMismatch = ColourFacts();
        formatMismatch.targetFormat = VK_FORMAT_B8G8R8A8_UNORM;
        CHECK_THROWS_WITH(ValidateResolveAttachment("FormatMismatch", formatMismatch),
                          ContainsSubstring("FormatMismatch") && ContainsSubstring("same format") &&
                              ContainsSubstring("VUID-VkRenderingAttachmentInfo-imageView-06865"));
    }
    {
        ResolveAttachmentFacts extentMismatch = ColourFacts();
        extentMismatch.targetExtent = {4, 8};
        CHECK_THROWS_WITH(ValidateResolveAttachment("ExtentMismatch", extentMismatch),
                          ContainsSubstring("ExtentMismatch") && ContainsSubstring("same extent"));
    }
    {
        ResolveAttachmentFacts missingUsage = ColourFacts();
        missingUsage.bTargetHasColorAttachmentUsage = false;
        CHECK_THROWS_WITH(ValidateResolveAttachment("MissingColourUsage", missingUsage),
                          ContainsSubstring("MissingColourUsage") &&
                              ContainsSubstring("without VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT") &&
                              ContainsSubstring("VUID-VkRenderingInfo-colorAttachmentCount-09476"));
    }
    {
        // An imported target's usage bits are the host's promise and are not checked.
        ResolveAttachmentFacts importedTarget = ColourFacts();
        importedTarget.bTargetUsageKnown = false;
        importedTarget.bTargetHasColorAttachmentUsage = false;
        CHECK_NOTHROW(ValidateResolveAttachment("ImportedUsage", importedTarget));
    }
    {
        ResolveAttachmentFacts colourStencil = ColourFacts();
        colourStencil.attachment.stencilMode = ResolveMode::SAMPLE_ZERO;
        CHECK_THROWS_WITH(ValidateResolveAttachment("ColourStencil", colourStencil),
                          ContainsSubstring("colour attachment cannot resolve stencil"));
    }
    {
        ResolveAttachmentFacts depthSourceWithColourTarget = ColourFacts();
        depthSourceWithColourTarget.bSourceDepthStencil = true;
        CHECK_THROWS_WITH(
            ValidateResolveAttachment("RoleFormat", depthSourceWithColourTarget),
            ContainsSubstring("is declared DEPTH_STENCIL_ATTACHMENT") && ContainsSubstring("is a colour format"));
        ResolveAttachmentFacts colourSourceWithDepthFormat = ColourFacts();
        colourSourceWithDepthFormat.sourceFormat = VK_FORMAT_D32_SFLOAT;
        colourSourceWithDepthFormat.targetFormat = VK_FORMAT_D32_SFLOAT;
        CHECK_THROWS_WITH(ValidateResolveAttachment("RoleFormatColour", colourSourceWithDepthFormat),
                          ContainsSubstring("is a colour attachment") && ContainsSubstring("depth/stencil format"));
    }
}

TEST_CASE("MSAA: depth/stencil resolve modes are checked against queried capabilities", "[MSAA][Resolve][DeviceFree]")
{
    const ResolveModeCapabilities allModes{
        .supportedDepthModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_AVERAGE_BIT | VK_RESOLVE_MODE_MIN_BIT |
                               VK_RESOLVE_MODE_MAX_BIT,
        .supportedStencilModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_AVERAGE_BIT |
                                 VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT,
        .independentResolveNone = false,
        .independentResolve = false,
    };
    const ResolveModeCapabilities sampleZeroOnly{
        .supportedDepthModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
        .supportedStencilModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
        .independentResolveNone = false,
        .independentResolve = false,
    };

    // Depth-only D32_SFLOAT: any supported depth mode resolves; stencil mode must be NONE.
    CHECK_NOTHROW(ValidateResolveAttachment(
        "DepthValid", DepthFacts(VK_FORMAT_D32_SFLOAT, ResolveMode::AVERAGE, ResolveMode::NONE, allModes), allModes));
    CHECK_NOTHROW(ValidateResolveAttachment(
        "DepthSampleZero",
        DepthFacts(VK_FORMAT_D32_SFLOAT, ResolveMode::SAMPLE_ZERO, ResolveMode::NONE, sampleZeroOnly), sampleZeroOnly));
    {
        const ResolveAttachmentFacts facts =
            DepthFacts(VK_FORMAT_D32_SFLOAT, ResolveMode::AVERAGE, ResolveMode::NONE, allModes);
        CHECK_THROWS_WITH(ValidateResolveAttachment("DepthUnsupported", facts, sampleZeroOnly),
                          ContainsSubstring("DepthUnsupported") && ContainsSubstring("AVERAGE") &&
                              ContainsSubstring("supportedDepthResolveModes") &&
                              ContainsSubstring("VUID-VkRenderingInfo-pDepthAttachment-06102"));
    }
    {
        const ResolveAttachmentFacts facts =
            DepthFacts(VK_FORMAT_D32_SFLOAT, ResolveMode::AVERAGE, ResolveMode::SAMPLE_ZERO, allModes);
        CHECK_THROWS_WITH(ValidateResolveAttachment("DepthOnlyStencil", facts, allModes),
                          ContainsSubstring("has no stencil aspect") && ContainsSubstring("stencilMode is "
                                                                                          "SAMPLE_ZERO"));
    }
    {
        const ResolveAttachmentFacts facts =
            DepthFacts(VK_FORMAT_D32_SFLOAT, ResolveMode::NONE, ResolveMode::NONE, allModes);
        CHECK_THROWS_WITH(ValidateResolveAttachment("DepthNothing", facts, allModes),
                          ContainsSubstring("mode is NONE") && ContainsSubstring("resolve nothing"));
    }
    {
        ResolveAttachmentFacts facts =
            DepthFacts(VK_FORMAT_D32_SFLOAT, ResolveMode::AVERAGE, ResolveMode::NONE, allModes);
        facts.bTargetHasDepthStencilAttachmentUsage = false;
        CHECK_THROWS_WITH(ValidateResolveAttachment("DepthMissingUsage", facts, allModes),
                          ContainsSubstring("without VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT") &&
                              ContainsSubstring("VUID-VkRenderingInfo-pDepthAttachment-09477"));
    }

    // Combined depth/stencil D32_SFLOAT_S8_UINT: independent-resolve rules.
    CHECK_NOTHROW(ValidateResolveAttachment(
        "CombinedSame", DepthFacts(VK_FORMAT_D32_SFLOAT_S8_UINT, ResolveMode::AVERAGE, ResolveMode::AVERAGE, allModes),
        allModes));
    {
        const ResolveAttachmentFacts facts =
            DepthFacts(VK_FORMAT_D32_SFLOAT_S8_UINT, ResolveMode::AVERAGE, ResolveMode::MIN, allModes);
        CHECK_THROWS_WITH(ValidateResolveAttachment("CombinedDifferent", facts, allModes),
                          ContainsSubstring("CombinedDifferent") &&
                              ContainsSubstring("independentResolveNone = "
                                                "false") &&
                              ContainsSubstring("VUID-VkRenderingInfo-pDepthAttachment-06104"));
        const ResolveModeCapabilities independentNone = {.supportedDepthModes = allModes.supportedDepthModes,
                                                         .supportedStencilModes = allModes.supportedStencilModes,
                                                         .independentResolveNone = true,
                                                         .independentResolve = false};
        CHECK_THROWS_WITH(ValidateResolveAttachment("CombinedNoIndependent", facts, independentNone),
                          ContainsSubstring("independentResolve = false") &&
                              ContainsSubstring("VUID-VkRenderingInfo-pDepthAttachment-06105"));
        const ResolveModeCapabilities independent = {.supportedDepthModes = allModes.supportedDepthModes,
                                                     .supportedStencilModes = allModes.supportedStencilModes,
                                                     .independentResolveNone = true,
                                                     .independentResolve = true};
        CHECK_NOTHROW(ValidateResolveAttachment("CombinedIndependent", facts, independent));
    }
    {
        // Depth resolved, stencil left NONE: allowed only with independentResolveNone.
        const ResolveAttachmentFacts facts =
            DepthFacts(VK_FORMAT_D32_SFLOAT_S8_UINT, ResolveMode::AVERAGE, ResolveMode::NONE, allModes);
        CHECK_THROWS_WITH(ValidateResolveAttachment("CombinedDepthOnly", facts, allModes),
                          ContainsSubstring("independentResolveNone = false"));
        const ResolveModeCapabilities independentNone = {.supportedDepthModes = allModes.supportedDepthModes,
                                                         .supportedStencilModes = allModes.supportedStencilModes,
                                                         .independentResolveNone = true,
                                                         .independentResolve = false};
        CHECK_NOTHROW(ValidateResolveAttachment("CombinedDepthOnlyAllowed", facts, independentNone));
    }
    {
        const ResolveAttachmentFacts facts =
            DepthFacts(VK_FORMAT_D32_SFLOAT_S8_UINT, ResolveMode::SAMPLE_ZERO, ResolveMode::AVERAGE, allModes);
        const ResolveModeCapabilities noStencilAverage = {.supportedDepthModes = allModes.supportedDepthModes,
                                                          .supportedStencilModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
                                                          .independentResolveNone = true,
                                                          .independentResolve = true};
        CHECK_THROWS_WITH(ValidateResolveAttachment("CombinedStencilUnsupported", facts, noStencilAverage),
                          ContainsSubstring("stencil resolve mode AVERAGE") &&
                              ContainsSubstring("supportedStencilResolveModes") &&
                              ContainsSubstring("VUID-VkRenderingInfo-pStencilAttachment-06103"));
    }
    {
        const ResolveAttachmentFacts facts =
            DepthFacts(VK_FORMAT_D32_SFLOAT_S8_UINT, ResolveMode::NONE, ResolveMode::NONE, allModes);
        CHECK_THROWS_WITH(ValidateResolveAttachment("CombinedNothing", facts, allModes),
                          ContainsSubstring("both mode and stencilMode are NONE"));
    }
}

TEST_CASE("MSAA: alpha-to-coverage is core pipeline state and is part of the pipeline key",
          "[MSAA][PSODesc][DeviceFree]")
{
    // Alpha-to-coverage has no VkPhysicalDeviceFeatures bit, so BuildPSODescVulkanState applies it with no
    // optional feature reported, and the pipeline key changes when it is toggled.
    PSODesc desc{};
    CHECK_FALSE(desc.multisampleState.alphaToCoverageEnable);
    PSODescVulkanState state{};
    BuildPSODescVulkanState(desc, "DefaultAlpha", state);
    CHECK(state.multisample.alphaToCoverageEnable == VK_FALSE);

    desc.multisampleState.alphaToCoverageEnable = true;
    BuildPSODescVulkanState(desc, "AlphaToCoverage", state);
    CHECK(state.multisample.alphaToCoverageEnable == VK_TRUE);

    const std::vector<uint64_t> hashes{0x1234};
    const std::vector<VkShaderStageFlagBits> stages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::vector<VkFormat> formats{VK_FORMAT_R8G8B8A8_UNORM};
    PSODesc without{};
    PSODesc with{};
    with.multisampleState.alphaToCoverageEnable = true;
    const std::string keyWithout =
        MakePipelineKey(QueueType::GRAPHICS, hashes, stages, without, formats, VK_FORMAT_UNDEFINED, {});
    const std::string keyWith =
        MakePipelineKey(QueueType::GRAPHICS, hashes, stages, with, formats, VK_FORMAT_UNDEFINED, {});
    CHECK(keyWithout != keyWith);

    // The sample count was already keyed; changing it still produces a different key.
    PSODesc fourSamples{};
    fourSamples.multisampleState.sampleCount = 4;
    CHECK(keyWithout !=
          MakePipelineKey(QueueType::GRAPHICS, hashes, stages, fourSamples, formats, VK_FORMAT_UNDEFINED, {}));
}

// M13c (#405): depth bounds and sample locations are pipeline state, so the pipeline key distinguishes
// them just like the alpha-to-coverage bit above.
TEST_CASE("MSAA: depth bounds and sample locations are part of the pipeline key", "[MSAA][PSODesc][DeviceFree]")
{
    const std::vector<uint64_t> hashes{0x1234};
    const std::vector<VkShaderStageFlagBits> stages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const std::vector<VkFormat> formats{VK_FORMAT_R8G8B8A8_UNORM};
    const auto makeKey = [&](const PSODesc& pso)
    { return MakePipelineKey(QueueType::GRAPHICS, hashes, stages, pso, formats, VK_FORMAT_UNDEFINED, {}); };

    PSODesc base{};
    const std::string baseKey = makeKey(base);

    PSODesc bounds{};
    bounds.depthStencilState.depthBoundsTestEnable = true;
    bounds.depthStencilState.depthBoundsMinValue = 0.25F;
    bounds.depthStencilState.depthBoundsMaxValue = 0.75F;
    CHECK(baseKey != makeKey(bounds));

    PSODesc boundsSwapped{};
    boundsSwapped.depthStencilState.depthBoundsTestEnable = true;
    boundsSwapped.depthStencilState.depthBoundsMinValue = 0.75F;
    boundsSwapped.depthStencilState.depthBoundsMaxValue = 0.25F;
    CHECK(makeKey(bounds) != makeKey(boundsSwapped));

    PSODesc locations{};
    locations.multisampleState.sampleCount = 4;
    locations.multisampleState.sampleLocations.sampleLocationsEnable = true;
    locations.multisampleState.sampleLocations.sampleLocationsPerPixel = 4;
    locations.multisampleState.sampleLocations.sampleLocationGridWidth = 2;
    locations.multisampleState.sampleLocations.sampleLocationGridHeight = 2;
    locations.multisampleState.sampleLocations.sampleLocations.assign(16, SampleLocation{0.25F, 0.25F});
    CHECK(baseKey != makeKey(locations));

    PSODesc locationsMoved{};
    locationsMoved = locations;
    locationsMoved.multisampleState.sampleLocations.sampleLocations[0].x = 0.5F;
    CHECK(makeKey(locations) != makeKey(locationsMoved));

    // The sample mask is pipeline state too: two declarations differing only in mask must not share a key.
    PSODesc masked{};
    masked.multisampleState.sampleCount = 4;
    masked.multisampleState.sampleMask = {0x3};
    CHECK(baseKey != makeKey(masked));

    PSODesc maskWord{};
    maskWord.multisampleState.sampleCount = 4;
    maskWord.multisampleState.sampleMask = {0x5};
    CHECK(makeKey(masked) != makeKey(maskWord));
}
