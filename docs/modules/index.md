# Module pages

One page for each public module of `include/stxlib/`, or for a family of
small ones. Each says what the module is, when to use it, what it
guarantees (memory, determinism, failure), gives a short example where one
helps, and states its limits. The headers are the reference; where a page
and a header differ, the header wins and the page is a defect.

| Page | Headers |
|---|---|
| [XML reader and writer](xml.md) | `xml.hpp` |
| [CONV: fields, transfers and surfaces](conv.md) | `conv.hpp` |
| [FFT](fft.md) | `fft.hpp` |
| [Drape: a plate over obstacles](drape.md) | `drape.hpp` |
| [Numeric text](numeric-text.md) | `numeric_text.hpp` |
| [Hash, ordered and frozen maps](maps.md) | `hash_map.hpp`, `ordered_map.hpp`, `frozen_map.hpp` |
| [Random numbers and entropy](random.md) | `random.hpp`, `entropy.hpp` |
| [Files and paths](files-and-paths.md) | `files.hpp`, `path.hpp` |
| [I/O: streams over pipes and sockets](io.md) | `io.hpp` |
| [Threads, locks and the atomic pool](threads.md) | `threads.hpp`, `thread_pool.hpp`, `atomic_word.hpp`, `stop_token.hpp`, `thread_records.hpp`, `thread_safety.hpp` |
| [Callbacks, UniqueCallback and trivial relocation](callables-and-relocation.md) | `unique_callback.hpp`, `callback.hpp`, `trivial_relocation.hpp`, `fallible_copy.hpp` |
| [Owned vocabulary](vocabulary.md) | `types.hpp`, `view.hpp`, `text_view.hpp`, `text.hpp`, `buffer.hpp`, `vector.hpp`, `optional.hpp`, `unique.hpp`, `shared.hpp`, `handle.hpp`, `identity.hpp`, `result.hpp`, `error.hpp`, `require.hpp`, `fail_fast.hpp`, `casts.hpp`, `inline_vector.hpp` |
| [Memory: the allocator, fixed regions and sealed pages](memory.md) | `memory.hpp`, `std_allocator.hpp`, `fixed_region.hpp`, `pages.hpp` |
| [Text processing](text.md) | `ascii.hpp`, `case_folding.hpp`, `transcode.hpp`, `unicode_properties.hpp`, `search.hpp`, `textlayout.hpp`, `markdown.hpp`, `syntax.hpp`, `json.hpp` |
| [Glyphs: fonts, shaping, hinting and rasterizing](glyphs.md) | `font_file.hpp`, `glyph_store.hpp`, `glyph_shape.hpp`, `glyph_hinter.hpp`, `glyph_mask.hpp`, `glyph_face.hpp` |
| [Other algorithms](algorithms.md) | `hash.hpp`, `crc32c.hpp`, `math.hpp`, `rounding.hpp`, `simd.hpp`, `heap.hpp`, `calendar.hpp`, `precedence.hpp`, `voting.hpp`, `row_height_index.hpp` |
| [Platform services](platform.md) | `capabilities.hpp`, `clocks.hpp`, `local_time.hpp`, `console.hpp`, `environment.hpp`, `events.hpp`, `children.hpp`, `desktop.hpp`, `process.hpp`, `terminal.hpp`, `pipes.hpp`, `wake.hpp`, `library.hpp`, `images.hpp`, `stack_trace.hpp`, `web.hpp`, `surface.hpp`, `channels.hpp`, `mcp.hpp`, `dbus.hpp`, `dbus_connection.hpp` |
| [The boundary: gates, shadow frames and trampolines](boundary.md) | `boundary.hpp`, `gate.hpp`, `shadow.hpp`, `trampoline.hpp`, `debugger_anchor.hpp` |

[Modules](../modules.md) lists the ported modules and their state.
