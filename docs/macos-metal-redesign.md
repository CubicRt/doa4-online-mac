# Native 4K Metal renderer redesign experiments

Experimental branch only; pushed baseline `830c7263` remains unchanged. All measurements use the actual native 3840×2160 renderer (scale 3), 2× guest MSAA, no MetalFX, offline CPU Tag on The Crash Club, Alpha-152 on both teams and Christie as partners. The benchmark isolates save/cache files, verifies character roster and stage, and reports windows from active combat only. Live fights are not deterministic and legitimate CPU tag transitions reduce load; comparisons of different fights are not exact A/B proof.

## Verified and rejected candidates

| Candidate | Correctness evidence | Performance decision |
| --- | --- | --- |
| Direct color attachment authority transfer | Nine GPU cases, zero byte mismatches; CPU authority model | Zero actual accepted transfers with lazy color enabled; leave off |
| Direct depth/stencil attachment authority transfer | Five actual layout GPU cases, ~33M direct words, no raw/native/guard mismatches | Engaged repeatedly during four-character select but no sustained combat improvement; existing lazy depth path already handles combat; leave off |
| In-pass RGB565 fragment resolve | C0/DC0/DSC0, blended draws, all endian variants, exact output + WAR guard | Accepted ~1/6 candidates; compute ~0.206ms vs fragment ~0.344ms and color-mask-none ~0.343ms. Reject |
| Apple imageblock tile resolve | Same exact GPU parity | Compute ~0.20ms vs tile ~0.35ms. Reject |
| Immutable 512² texture lease | Wide/cropped buffer alias parity passes, explicit swizzle composition required; padding preserved | Census: every resolve followed by Load, no clear. Only ~4/24 heavy-menu first draws are strict replacement, full COW/lease complexity unjustified. Reject |
| Bounded 1× map pass | Exact all samples/padding/reopen | ~0.002ms/pass or less. Reject |
| Bounded 2× scene Load | Actual 1920×2208 backing, 1920×2160 render area, exact parity/reopen | Full overwrite microtest ~0.14ms faster. **Discard or Clear is invalid**: Metal touches rows through 2176, corrupting 61,440 padding samples. Load only may be viable |
| Early gamma queue-before-publication | CPU admission model, preserves same queue and mailbox visibility, current snapshot identity revalidated | Actual route active; gamma-on 58.9 median /55.0 min with tags, gamma-off 58.9/50.4 with both Alphas, different fights. No conclusive improvement |
| Independent guest publication components | CPU exact chronological partition, 1024 randomized layouts | In heavy combat 14,400 KiB of independent resolve records completed ~6.2–6.5ms before final tag; worth testing staged publication without changing visibility |

The old executable recorded 52.5 median FPS for a held four-character menu earlier, but subsequent matched old-executable run measured 47.2 median /47.1 min (1494 draws/frame); machine/run variance is substantial despite reported nominal thermal state. The latest unchanged-route combat control had 58.9 median /50.4 min (17/17 active checkpoints both Alphas); heavy windows 58.3 median. No claim of locked 60 FPS until repeated heavy windows pass. Previous baseline was preserved byte-for-byte.

## Reproduction

`DOA4_MAC_4K_PERF=1 DOA4_MAC_TAG_PERF=1 XE_METAL_ENCODER_STATUS=0 XE_METAL_DOA4_DEFER_SCENE_COLOR_CLEAR=1 XE_METAL_DOA4_4K_UNMAPPED_LEAD_DRAWS=96 XE_METAL_ENCODE_SPINS=16384 XE_METAL_ENCODE_PUBLISH_BYTES=1024 python3 -B tools/macos_tag_benchmark.py --msaa --scale 3 --fullscreen --exclusive-resolution 3840x2160 --seconds 60 --long-match`

Use `--tag-select-seconds 25` for the fixed four-model selection screen and `--warm-cache-from` with the cache directory from a prior benchmark. Use `DOA4_MAC_BUILD_DIR` for the preserved runtime; verify its loaded SDK module path. All redesign flags default off. See `tools/macos_render_parity.md` for strict A/A and A/B exact output gate; standalone GPU parity is not a substitute for deterministic end-to-end replay.

## Follow-up results

- Safe component publication: the production route staged four 14,400 KiB records roughly six milliseconds before final acquisition in heavy combat, completing 128/128 batches per window and moving ~0.22–0.25 ms/frame of CPU publication off the final wait. Physical shared-buffer writes are deferred until all previously committed GPU submissions have completed. CPU ordering/partial-page/timeout tests pass; integrated game had zero GPU faults. No conclusive isolated FPS improvement.
- Bounded 2× **Load** route engaged in menus but was not seen in heavy combat with the current clear paths. No conclusive combat benefit.
- Exact 565 census: at heavy selection 24 candidate 512² resolves/frame, 20 forwarded and unused; in heavy Alpha combat 12/frame, 10 forwarded and unused. In the full original census, 38,346 native GPU writes and 31,952 forwarded-unused retired generations. No actual texture service, fit, assembly, presentation or host readback observed. Refined accepted-parent census: 7,652 retired native generations, all unused, no accepted parent (1,512 conservative candidate queries). The standalone exact GPU pack+forward comparison passes all four endian combinations and saves ~0.077–0.081 ms per removed snapshot. Narrow integrated omission eliminates five out of six, wider opt-in also eliminates genuine forward misses after exact packed scatter; neither has been promoted as a default. Tests: `tests/macos/check_native565_snapshot_omit.py`, `tests/macos/skip_565_snapshot_gpu.mm`.
- Automated Watch Tag (Title → Start → Left×7 → A → Right → A) is verified with menu/active guest mode `(12,12)`, timer 255, stage ID 0x24, both Alpha/Christie rosters. It sends no gameplay inputs after setup. `python3 -B tools/macos_offline_benchmark.py --watch-tag --stage crash-club --msaa --scale 3 --fullscreen --exclusive-resolution 3840x2160 --seconds 90` is the sustained CPU-vs-CPU fixture. A 25-second verified Watch Tag run combining narrow omission and safe component publication had both Alphas in all 16 checks, 58.8 median /56.5 min, no faults. It did not pass strict 60.
