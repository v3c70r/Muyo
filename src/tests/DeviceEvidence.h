/// @file
/// @brief Device-free test-support helpers for the evidence the suite states about its devices: when a
///        fixture's `[test device]` claim must be printed again (#157), and how two enumeration rounds
///        compare.
///
/// Nothing here includes a Vulkan header or creates an instance: the fixtures and the enumeration probe
/// are the only callers that touch Vulkan, and the decisions they make from a device name or a device list
/// are pure, so `tests` can cover them on a machine with no device.
#pragma once

#include <algorithm>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Muyo::TestSupport
{
/// One fixture's claim about the device it created, in the fields its `[test device]` line states them.
struct DeviceClaim
{
    std::string deviceName;                 ///< The selected device's `VkPhysicalDeviceProperties::deviceName`.
    bool bValidationLayerEnabled = false;   ///< The fixture's instance enabled the validation layer.
    bool bDebugMessengerInstalled = false;  ///< The fixture installed a debug-utils messenger.
};

/// Why `DeviceClaimLog::Observe` asked for a new `[test device]` line that is not the run's first.
struct DeviceClaimChange
{
    bool bFirst = false;              ///< The run's first claim; the opening line is always printed.
    bool bDeviceChanged = false;      ///< The selected device is not the one the previous line described.
    bool bValidationChanged = false;  ///< Same device; the validation/messenger scope differs.
    std::string previousDeviceName;   ///< The device the previous printed line described.
    std::string firstDeviceName;      ///< The device the run started on.
};

/// Decides when a fixture must print a new `[test device]` line.
///
/// The first claim is always printed. A later claim repeats the line when the selected device changed - the
/// #157 mid-run fallback - or when the validation scope differs, so every line describes the part of the
/// run it covers and a run that moved cannot keep an opening claim for the whole suite. Repeating the same
/// claim is silent, which keeps the long-established one-line-per-run shape when nothing moved.
class DeviceClaimLog
{
public:
    /// Records one fixture's claim and decides whether the fixture prints a line.
    /// @param claim The device name and validation state of the fixture that just created its device.
    /// @return The reason a line is due, or an empty optional when this claim repeats the previous line.
    std::optional<DeviceClaimChange> Observe(const DeviceClaim& claim)
    {
        DeviceClaimChange change;
        if (!m_bObserved)
        {
            m_bObserved = true;
            m_firstDeviceName = claim.deviceName;
            m_lastDeviceName = claim.deviceName;
            m_bValidationLayerEnabled = claim.bValidationLayerEnabled;
            m_bDebugMessengerInstalled = claim.bDebugMessengerInstalled;
            change.bFirst = true;
            change.firstDeviceName = m_firstDeviceName;
            return change;
        }

        change.firstDeviceName = m_firstDeviceName;
        change.bDeviceChanged = claim.deviceName != m_lastDeviceName;
        change.bValidationChanged = claim.bValidationLayerEnabled != m_bValidationLayerEnabled ||
                                    claim.bDebugMessengerInstalled != m_bDebugMessengerInstalled;
        if (!change.bDeviceChanged && !change.bValidationChanged)
        {
            return std::nullopt;
        }

        change.previousDeviceName = m_lastDeviceName;
        m_lastDeviceName = claim.deviceName;
        m_bValidationLayerEnabled = claim.bValidationLayerEnabled;
        m_bDebugMessengerInstalled = claim.bDebugMessengerInstalled;
        return change;
    }

    /// @return The device the run started on, or empty before the first observation.
    const std::string& GetFirstDeviceName() const { return m_firstDeviceName; }
    /// @return The device the most recently printed line described, or empty before the first observation.
    const std::string& GetLastDeviceName() const { return m_lastDeviceName; }
    /// @return True once a claim has been observed.
    bool HasObserved() const { return m_bObserved; }

private:
    bool m_bObserved = false;
    bool m_bValidationLayerEnabled = false;
    bool m_bDebugMessengerInstalled = false;
    std::string m_firstDeviceName;
    std::string m_lastDeviceName;
};

/// Formats the suffix a repeated `[test device]` line carries.
/// @param change The change `DeviceClaimLog::Observe` reported for this fixture.
/// @param current The claim being printed.
/// @return An empty string for the run's first line; otherwise a suffix naming the previous and current
///         devices and, when only the validation scope changed, saying so.
inline std::string FormatDeviceClaimChange(const DeviceClaimChange& change, const DeviceClaim& current)
{
    if (change.bFirst)
    {
        return {};
    }
    if (change.bDeviceChanged)
    {
        std::string notice = " - DEVICE CHANGED MID-RUN: previous='" + change.previousDeviceName + "', current='" +
                             current.deviceName + "' (run started on '" + change.firstDeviceName +
                             "'); fixtures before this line ran on '" + change.previousDeviceName +
                             "' or an earlier device";
        if (change.bValidationChanged)
        {
            notice += "; validation scope also changed";
        }
        return notice;
    }
    if (change.bValidationChanged)
    {
        return " - VALIDATION SCOPE CHANGED: same device '" + current.deviceName + "'";
    }
    return {};
}

/// One round of physical-device enumeration.
struct DeviceEnumerationSnapshot
{
    std::vector<std::string> deviceNames;  ///< Enumerated device names, in enumeration order.
    std::string selectedDeviceName;        ///< The device the host selected (the #141 pinned device).
};

/// How one enumeration round differs from the baseline round.
struct DeviceSetChange
{
    std::vector<std::string> missing;  ///< Baseline devices absent from this round, sorted.
    std::vector<std::string> added;    ///< Devices present in this round but not the baseline, sorted.
    bool bSelectedChanged = false;     ///< The selected device is not the one the baseline selected.
    std::string baselineSelectedDeviceName;
    std::string selectedDeviceName;

    /// @return True when the device set and the selected device match the baseline.
    bool IsEmpty() const { return missing.empty() && added.empty() && !bSelectedChanged; }
};

/// Compares an enumeration round against the baseline by device set and selected device.
/// @param baseline The probe's first round.
/// @param current A later round.
/// @return The missing and added device names (sorted) and whether the selected device moved. Enumeration
///         order alone is not a change: the #141 pin selects by name, and the loader does not promise a
///         stable order.
inline DeviceSetChange CompareDeviceEnumeration(const DeviceEnumerationSnapshot& baseline,
                                                const DeviceEnumerationSnapshot& current)
{
    const std::set<std::string> baselineSet(baseline.deviceNames.begin(), baseline.deviceNames.end());
    const std::set<std::string> currentSet(current.deviceNames.begin(), current.deviceNames.end());
    DeviceSetChange change;
    std::set_difference(baselineSet.begin(), baselineSet.end(), currentSet.begin(), currentSet.end(),
                        std::back_inserter(change.missing));
    std::set_difference(currentSet.begin(), currentSet.end(), baselineSet.begin(), baselineSet.end(),
                        std::back_inserter(change.added));
    change.bSelectedChanged = baseline.selectedDeviceName != current.selectedDeviceName;
    change.baselineSelectedDeviceName = baseline.selectedDeviceName;
    change.selectedDeviceName = current.selectedDeviceName;
    return change;
}
}  // namespace Muyo::TestSupport
