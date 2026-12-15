// Device-free coverage for the two pieces of evidence the suite states about its devices (#157):
//
//  * a fixture's `[test device]` claim is printed once per run while the device stays put, and printed
//    again - naming the previous and current devices - when the selected device moves mid-run; and
//  * the enumeration probe compares rounds by device set, so a dropped device is reported while a mere
//    enumeration-order change is not.
//
// The state machines are fed synthetic names here, so the behaviour is covered on any machine. The
// hardware half - whether the loader actually drops a device - belongs to `rg_tests`' `[Tooling]` probe
// and to the review machine that has the second physical device.

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <string>

#include "DeviceEvidence.h"

namespace
{
using namespace Muyo::TestSupport;

constexpr const char* sGpu = "NVIDIA GeForce RTX 3090";
constexpr const char* sLlvmpipe = "llvmpipe (LLVM 21.1.8, 256 bits)";
}  // namespace

TEST_CASE("Device evidence: a mid-run device fallback prints a new [test device] claim with both names",
          "[Tooling][DeviceEvidence]")
{
    DeviceClaimLog claimLog;
    const DeviceClaim onGpu{sGpu, true, true};
    CHECK_FALSE(claimLog.HasObserved());

    const auto first = claimLog.Observe(onGpu);
    REQUIRE(first.has_value());
    CHECK(first->bFirst);
    CHECK(claimLog.HasObserved());
    CHECK_FALSE(first->bDeviceChanged);
    CHECK_FALSE(first->bValidationChanged);
    CHECK(claimLog.GetFirstDeviceName() == sGpu);
    CHECK(claimLog.GetLastDeviceName() == sGpu);
    CHECK(FormatDeviceClaimChange(*first, onGpu).empty());

    // A second fixture that creates its device on the same device with the same validation scope keeps the
    // established one-line shape.
    CHECK_FALSE(claimLog.Observe(onGpu).has_value());
    CHECK(claimLog.GetLastDeviceName() == sGpu);

    // The #157 fallback: the pinned device is no longer enumerated and this fixture lands on another one.
    // The claim must be printed again, and must name both the previous and the current device so a reader
    // can see which part of the run each device claim covers.
    const DeviceClaim onLlvmpipe{sLlvmpipe, true, true};
    const auto fallback = claimLog.Observe(onLlvmpipe);
    REQUIRE(fallback.has_value());
    CHECK_FALSE(fallback->bFirst);
    CHECK(fallback->bDeviceChanged);
    CHECK_FALSE(fallback->bValidationChanged);
    CHECK(fallback->previousDeviceName == sGpu);
    CHECK(fallback->firstDeviceName == sGpu);
    CHECK(claimLog.GetFirstDeviceName() == sGpu);
    CHECK(claimLog.GetLastDeviceName() == sLlvmpipe);

    const std::string notice = FormatDeviceClaimChange(*fallback, onLlvmpipe);
    CHECK_THAT(notice, Catch::Matchers::ContainsSubstring("DEVICE CHANGED MID-RUN"));
    CHECK_THAT(notice, Catch::Matchers::ContainsSubstring(sGpu));
    CHECK_THAT(notice, Catch::Matchers::ContainsSubstring(sLlvmpipe));

    // Repeating the fallback device is silent again, and the run still remembers where it started.
    CHECK_FALSE(claimLog.Observe(onLlvmpipe).has_value());
    CHECK(claimLog.GetFirstDeviceName() == sGpu);
}

TEST_CASE("Device evidence: returning to the starting device and a validation-scope change each print",
          "[Tooling][DeviceEvidence]")
{
    // A run can move more than once (NVIDIA -> llvmpipe -> NVIDIA, or two physical devices swapping rank).
    // Comparing against the previous printed line, rather than only against the first, is what makes the
    // return to the starting device visible too.
    DeviceClaimLog claimLog;
    const DeviceClaim gpuValidated{sGpu, true, true};
    REQUIRE(claimLog.Observe(gpuValidated).has_value());

    const DeviceClaim llvmpipeValidated{sLlvmpipe, true, true};
    const auto toLlvmpipe = claimLog.Observe(llvmpipeValidated);
    REQUIRE(toLlvmpipe.has_value());
    CHECK(toLlvmpipe->bDeviceChanged);
    CHECK(toLlvmpipe->previousDeviceName == sGpu);
    CHECK(toLlvmpipe->firstDeviceName == sGpu);

    const auto backToGpu = claimLog.Observe(gpuValidated);
    REQUIRE(backToGpu.has_value());
    CHECK(backToGpu->bDeviceChanged);
    CHECK(backToGpu->previousDeviceName == sLlvmpipe);
    CHECK(backToGpu->firstDeviceName == sGpu);
    const std::string backNotice = FormatDeviceClaimChange(*backToGpu, gpuValidated);
    CHECK_THAT(backNotice, Catch::Matchers::ContainsSubstring(sLlvmpipe));
    CHECK_THAT(backNotice, Catch::Matchers::ContainsSubstring(sGpu));

    // The same device with a different validation scope is a different claim: a fixture that enabled
    // validation must not be covered by an earlier line that said validation was off.
    const DeviceClaim gpuUnvalidated{sGpu, false, false};
    const auto scopeChange = claimLog.Observe(gpuUnvalidated);
    REQUIRE(scopeChange.has_value());
    CHECK_FALSE(scopeChange->bDeviceChanged);
    CHECK(scopeChange->bValidationChanged);
    CHECK(scopeChange->previousDeviceName == sGpu);
    const std::string scopeNotice = FormatDeviceClaimChange(*scopeChange, gpuUnvalidated);
    CHECK_THAT(scopeNotice, Catch::Matchers::ContainsSubstring("VALIDATION SCOPE CHANGED"));
    CHECK_THAT(scopeNotice, Catch::Matchers::ContainsSubstring(sGpu));

    // The messenger state is part of the same claim: installing one changes it even with the layer still on.
    const DeviceClaim gpuMessengerOnly{sGpu, false, true};
    const auto messengerChange = claimLog.Observe(gpuMessengerOnly);
    REQUIRE(messengerChange.has_value());
    CHECK_FALSE(messengerChange->bDeviceChanged);
    CHECK(messengerChange->bValidationChanged);
}

TEST_CASE("Device evidence: enumeration rounds compare by device set and selected device, not order",
          "[Tooling][DeviceEvidence]")
{
    const DeviceEnumerationSnapshot baseline{{"NVIDIA GeForce RTX 3090", "llvmpipe (LLVM 21.1.8, 256 bits)"},
                                             "NVIDIA GeForce RTX 3090"};

    // The loader does not promise a stable enumeration order, and #141 pins by name, so order alone is not
    // a change. Comparing sets here is what keeps the probe from flagging a harmless reorder.
    const DeviceEnumerationSnapshot reordered{{"llvmpipe (LLVM 21.1.8, 256 bits)", "NVIDIA GeForce RTX 3090"},
                                              "NVIDIA GeForce RTX 3090"};
    CHECK(CompareDeviceEnumeration(baseline, reordered).IsEmpty());

    // The #157 observation: the pinned NVIDIA device is missing from a later round.
    const DeviceEnumerationSnapshot dropped{{"llvmpipe (LLVM 21.1.8, 256 bits)"}, "llvmpipe (LLVM 21.1.8, 256 bits)"};
    const DeviceSetChange drop = CompareDeviceEnumeration(baseline, dropped);
    CHECK_FALSE(drop.IsEmpty());
    CHECK(drop.missing == std::vector<std::string>{"NVIDIA GeForce RTX 3090"});
    CHECK(drop.added.empty());
    CHECK(drop.bSelectedChanged);
    CHECK(drop.baselineSelectedDeviceName == "NVIDIA GeForce RTX 3090");
    CHECK(drop.selectedDeviceName == "llvmpipe (LLVM 21.1.8, 256 bits)");

    // A dropped device is enough on its own: even if the host still reports the baseline selection, the
    // set change makes the round a failure.
    const DeviceEnumerationSnapshot missingOnly{{"llvmpipe (LLVM 21.1.8, 256 bits)"}, "NVIDIA GeForce RTX 3090"};
    const DeviceSetChange missing = CompareDeviceEnumeration(baseline, missingOnly);
    CHECK_FALSE(missing.IsEmpty());
    CHECK(missing.missing == std::vector<std::string>{"NVIDIA GeForce RTX 3090"});
    CHECK_FALSE(missing.bSelectedChanged);

    // A device that was not there at the start is a set change too, and the diff is sorted.
    const DeviceEnumerationSnapshot extra{
        {"llvmpipe (LLVM 21.1.8, 256 bits)", "NVIDIA GeForce RTX 3090", "AMD Radeon Graphics (RADV REMBRANDT)"},
        "NVIDIA GeForce RTX 3090"};
    const DeviceSetChange added = CompareDeviceEnumeration(baseline, extra);
    CHECK_FALSE(added.IsEmpty());
    CHECK(added.missing.empty());
    CHECK(added.added == std::vector<std::string>{"AMD Radeon Graphics (RADV REMBRANDT)"});

    // Baseline order does not leak into the reported diff: missing names are sorted.
    const DeviceEnumerationSnapshot baselineUnsorted{{"C", "A", "B"}, "C"};
    const DeviceSetChange fromUnsorted = CompareDeviceEnumeration(baselineUnsorted, DeviceEnumerationSnapshot{});
    CHECK(fromUnsorted.missing == std::vector<std::string>{"A", "B", "C"});
    CHECK(fromUnsorted.bSelectedChanged);
}
