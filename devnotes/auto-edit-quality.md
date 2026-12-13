# Auto Edit for bright and low-light photographs

Open **Light & look…** in the editor’s Auto menu or right-click a browser selection and open **Auto Edit**. Choose a light preference, confirm with **OK**, then run a recipe. Each recipe builds a new edit from a neutral preview. Save a profile first if you want to keep an existing creative edit for comparison.

**Auto** follows the light in each frame. **Light** opens shadows and **Dark** deepens them. These choices shape the curve separately from the exposure estimate. **Creative strength** controls the amount of styling. At zero, technical corrections and the base curve remain.

| Same source | Light interpretation | Dark interpretation | Preserve in both |
| --- | --- | --- | --- |
| Portrait by a window | Open the shaded cheek and soften the transition into the curtain | Keep the room deep and let light on the cheek define the face | Shape across the face, fabric detail and the color of the light |
| Rainy street with neon | Reveal the pavement and reflections in the lower midtones | Let alleys fall toward black and keep small pools of light | Separation between the sign, its glow and the reflection |
| Late sun on a hillside | Keep grass and cloud texture luminous | Hold the foreground in shade and emphasize the sunlit ridge | Warm light against cooler shade, without turning every green yellow |

## Choosing a recipe

- **Neutral Auto Edit** meters exposure and shapes the master and RGB curves. The analysis uses the crop, tonal distribution, clipped channels, noise and subject brightness. It limits RAW white balance changes in colored light.
- **Auto Grade** adds scene-dependent shadow, midtone and highlight color, vibrance and contrast. It reduces the color treatment for very neutral scenes and uses skin and lighting cues to guide the palette.
- **Auto Grade + Film Lab V2** evaluates seven stocks using scene features and samples of the film engine’s response to a ramp and color patches. It uses a lighter color grade alongside the film, reduces grain in noisy frames and adjusts halation for highlights. The stock response is calculated once per process.

Subject and sky adjustments are editable local spots. The automatic placement uses image regions and color cues and can misidentify a subject. On a single photo, click the preview in **Light & look…** to guide placement. Right-click to clear the point. Disable **Add editable subject and sky masks** to skip these corrections.

## Matching a shoot

1. Finish one photo and select it alone. Open **Light & look…**, choose **Use this edit as the reference for this session** and confirm.
2. Select similar photos and choose **Match reference**. The browser skips the reference itself. Matching carries curves, grading, vibrance and film across the selection. Each destination keeps its own geometry and receives independent metering, white balance and local adjustments.
3. Check a frame from each change of light. Matching reduces film and wheel saturation as similarity drops and skips the transfer for very different scenes. The reference supplies the curves when a match succeeds.

When you run **Match reference** on a batch, Steep also reduces small exposure differences in groups of at least three similar frames with camera and capture-time metadata. The adjustment is limited to 0.1 EV. Frames at least 0.4 EV from the group median keep their exposure.

## Personal preferences

Choose **Learn from this edit on this device** on a finished photo to add an example. **Use my preferred looks** applies preferences from similar examples to future edits. The examples summarize scene characteristics, contrast, midtones, color and stock choice. Learning happens only when explicitly requested.

The settings directory contains `auto-edit.ini` with the controls and up to 64 numeric examples. The file stores no photos or filenames. The reference and subject point stay in memory. To remove the examples select **Forget all saved examples on OK**, leave learning unchecked and confirm.

## Regression checks

Configure a separate build with `-DSTEEP_TEST_AUTO_EDIT=ON`. This replaces the GUI entry point with `tools/test_auto_edit.cc`. Set `RT_SETTINGS` and `RT_CACHE` to disposable directories. The driver writes test profiles there. Run it with no arguments for synthetic checks or pass photo paths for sequential and parallel comparisons, PP3 reloads and preview rendering. Set `STEEP_TEST_LOOK_DIALOG=1` with photo paths to exercise the settings dialog. That check saves a preference example.

The timed portion covers warm parallel recipe analysis. Sidecar persistence, preview rendering and UI work are outside that measurement. Repeated copies of a file test scheduling and profile consistency. They count as one scene for visual assessment.

## Visual assessment still needed

Build a reference set of at least 60 independent scenes with RAW and JPEG examples. Include exposure brackets and bursts. Keep every frame from a shoot in the same tuning or holdout group and reserve a third of the shoots for blind comparison. Save current PP3s and 16-bit renders before tuning. Include these cases.

| Scene | Preserve | Watch for |
| --- | --- | --- |
| Snow, white dress, bright sky | Luminous whites with texture | Gray whites, clipped channels, cyan shift |
| Face against a bright window | Face brightness and natural skin hue | Flat backgrounds, heavy shadow noise |
| Daylight frame underexposed by 1–3 stops | Recoverable midtone detail | Mistaking an exposure error for night |
| Night street, concert, candlelight | Deep blacks, colored lights, deliberate warmth | Gray shadows, clipped neon, excessive halation |
| Portraits across skin tones and lighting | Consistent hue from shadow to highlight | Orange casts, overcooling, false skin detections on wood |
| Neutral, monochrome and saturated scenes | Intentional palette and smooth transitions | Unwanted split tone, color clipping, stock changes between frames |

Compare blind pairs at fit-to-screen and at 100% on a color-managed display. Record preference, clipping, skin hue, noisy shadows, stock changes and how much correction the photographer needs for each recipe. Review failures individually, especially scenes where the photographer intended a silhouette.

## Measuring batch performance

Set `STEEP_FILESEL_LOG=1` before launch and inspect `steep-fileSel.log` in the Windows user profile. The `[autoEditBatch] finish` line records the first successful application and total elapsed time through panel refresh. `[pasteProfile]` reports the full-paste total. Deferred thumbnail painting is outside these measurements. Log output includes filenames, so keep it local.

Benchmark 1, 60 and 500 files with cold embedded RAW previews and warm caches. Alternate builds across five runs on the same hardware. Record time to first applied photo, total time including sidecar writes and panel refresh, peak memory and long UI stalls. Include full profile paste. Keep quality changes within 5% of the optimized warm batch median. If writes dominate, profile them separately before moving any persistence off GTK. Test closing the browser during analysis and handling a failed file in the middle of a selection.
