# Debug support (`muyo_debug`)

`muyo_debug` is the development-only support surface: the validation-layer opt-in, a capture-tool
abstraction with a RenderDoc backend, and the lane layout that draws one execution of the graph as
queue lanes. It exists so that [the device layer](RenderDevice.md) and
[the render graph](RenderGraph.md) contain no host policy: a library client links `muyo_device`
and gets neither a validation layer nor a debug messenger (#58), and a host that wants them takes
them from here.

**It is not part of the package.** The target is neither installed nor exported, so a consumer of
`find_package(muyo_rg)` never sees it, and nothing in it is a package guarantee. Its consumers are the
in-tree `tests` binary (the capture-tool abstraction and the trace lane layout) and a first-party host
that adds this repository as a subdirectory and links the target (`muyo-llm` does, for
`InitializeDeviceWithValidation`). The device test host in `rg_tests` does not link `muyo_debug`: it opts
into validation with the device's two calls directly. The renderer keeps its own copies of the
host-policy half (#318). The target is a documented module all the same: every public entity in its
headers is described, and `DebugSupport-api.md` is generated from them. A consumer of the installed
package opts in with the installed `VkRenderDevice` calls instead; [RenderDevice.md](RenderDevice.md),
"Validation and the debug messenger", has the copyable lines (#343).

## What is where

| Header | What it is for |
| --- | --- |
| `Validation.h` | `InitializeDeviceWithValidation`: the validation opt-in for a host that links `muyo_debug`. |
| `CaptureTool.h` | The `ICaptureTool` interface, the no-op default, and the process-wide installed tool. |
| `RenderDocCaptureTool.h` | RenderDoc as a capture backend. |
| `RenderDoc.h` | The RenderDoc in-process API and the RAII frame-capture scope. |
| `ScopedMarker.h` | `ScopedMarker`: a Vulkan debug label plus a capture-tool marker, closed at the end of a scope. |
| `RenderGraphLaneLayout.h` | The geometry that lays one execution out as queue lanes. |

## Validation is the host's choice

`VkRenderDevice::Initialize` enables only what it is given. `InitializeDeviceWithValidation(device,
extensions)` is the opt-in a host that adds this repository as a subdirectory can link (`muyo-llm`
does): it requests `VK_LAYER_KHRONOS_validation`, appends `VK_EXT_debug_utils` unless your list already
names it, and installs a messenger whose callback aborts the run on a validation `ERROR`. The layer name
is `GetValidationLayerName()` and the extension `GetValidationExtensionName()`, for a host that
assembles the lists itself.

An installed-package consumer cannot include `Debug/Validation.h`: it makes the same requests with
installed headers - see [RenderDevice.md](RenderDevice.md), "Validation and the debug messenger", for
the copyable lines (#343).

<!-- example: validation_opt_in.cpp -->
```cpp
#include "Debug/Validation.h"
#include "VkRenderDevice.h"

// Validation in a debug build, and nothing the release build did not ask for.
void CreateInstance(Muyo::VkRenderDevice& device)
{
#ifdef NDEBUG
    device.Initialize({}, {});  // no layer, no messenger: the host asked for neither
#else
    Muyo::InitializeDeviceWithValidation(&device, {});
#endif
}
```

`InitializeDebugMessenger()` on an initialized instance is the manual form, once the instance
extension is enabled; `DestroyDebugMessenger()` and `Unintialize()` both remove it. A validation
message at `ERROR` severity reaches the callback and aborts through `FatalAbort`, so a validation
error fails the run instead of decorating it.

## Capture tools

`ICaptureTool` is what a *host* chooses and the library does not know: begin and end a capture, open
and close named markers, attach an annotation. `SetCaptureTool(tool)` installs a backend for the
process, `GetCaptureTool()` returns the installed one or the no-op default - never null, so no call
site needs a check - and `IsCaptureToolAvailable()` says whether a real backend is installed and can
capture in this process.

<!-- example: capture_tool.cpp -->
```cpp
#include "Debug/CaptureTool.h"
#include "Debug/RenderDocCaptureTool.h"

// Captures one frame's work when RenderDoc is injected; records it either way.
void CaptureOneFrame(Muyo::ICaptureTool& tool, void (*recordAndSubmit)())
{
    if (tool.IsAvailable())
    {
        tool.BeginCapture();
    }
    recordAndSubmit();
    if (tool.IsAvailable())
    {
        tool.EndCapture();
    }
}

// Installs RenderDoc as the process's backend; the capture name is the file-path template.
void InstallRenderDoc()
{
    static Muyo::RenderDocCaptureTool backend("capture/muyo_frame");
    Muyo::SetCaptureTool(&backend);
}
```

The RenderDoc backend reports itself available only when RenderDoc is injected into the process
(`GetRenderDocAPI()` non-null), and its capture is `RenderDocScopedCapture`: one frame, bounded by
the scope, and only the outermost of nested scopes drives the capture, because RenderDoc forbids
overlapping captures. Its markers are deliberately no-ops: the Vulkan debug labels the library
already emits are what the capture shows.

A backend that has its own marker API - a vendor profiler's user ranges - implements `BeginMarker`
instead. `ScopedCaptureMarker` opens a marker on the installed tool and closes it when it is
destroyed; `ScopedMarker` composes one of those with a Vulkan debug label, and is how a node's scope
is named in both a capture and the validation output ([RenderDevice.md](RenderDevice.md),
"Diagnostics and the error contract").

## The trace as lanes

`BuildLaneLayout(trace, viewport)` turns the `RenderGraphTrace` of one execution into blocks and
arrows: one lane per queue, one block per segment or host-side node, and an arrow for every
dependency that crosses lanes. It answers "what ran, in what order, on which queue, and what was
handed to what". The default is a **sequence view** - a block's width follows its node count - and
when the trace carries measured, comparable timestamps (`scope.timestamps.bKnown` and
`bSharedDomain`; `RenderGraph.md`, "Traces and GPU timings") it becomes a **duration view**: a
measured block sits at its measured begin and spans its measured duration, `zoom` scales that axis,
and unmeasured blocks and host nodes trail the measured span at `minSegmentWidth`. It is pure and
device-free, so a test can assert the geometry without a GPU. A bubble overlay is not part of
`LaneLayout` yet; `Analyse` reports the bubbles, and drawing them remains a #197 follow-up.

<!-- example: trace_lane_layout.cpp -->
```cpp
#include "Debug/RenderGraphLaneLayout.h"
#include "RenderGraph/RenderGraphTrace.h"

// How many blocks an execution lays out as, for a viewport of the given width.
std::size_t BlockCountForWidth(const Muyo::RenderGraph::RenderGraphTrace& trace, float width)
{
    const Muyo::LaneViewport viewport{.width = width};
    const Muyo::LaneLayout layout = Muyo::BuildLaneLayout(trace, viewport);
    return layout.blocks.size();
}
```

## Headers of the target

The list is canonical in `scripts/api_docs.py` (the `DebugSupport` module of `MODULES`) and is
reproduced in the checked block below.

<!-- public-surface:begin -->
**Headers (development-only, not installed):**

- `CaptureTool.h`
- `RenderDoc.h`
- `RenderDocCaptureTool.h`
- `RenderGraphLaneLayout.h`
- `ScopedMarker.h`
- `Validation.h`
<!-- public-surface:end -->
