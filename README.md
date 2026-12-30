# Slate

Slate is a native text editor for Linux, macOS, iPhone, iPad, and Android. All editions use the same C++20 document engine to open multi-gigabyte files without building a full text buffer or line index. File tabs and back/forward arrows let you revisit documents and resume editing.

## Apple and Android apps

- For **iOS 17+, iPadOS 17+, and macOS 14+**, open `apple/Slate.xcodeproj` in Xcode, select the **Slate** scheme, choose a simulator or **My Mac**, and run. For a physical iPhone or iPad, select your development team under Signing & Capabilities. SwiftUI supplies the shared UI, with native text editing on each platform.
- For **Android**, open `android/` in Android Studio, or run `./gradlew :app:assembleDebug` from that directory with JDK 17 and the Android SDK installed. With a device or emulator connected, run `./gradlew :app:installDebug`. The debug APK is in `android/app/build/outputs/apk/debug/`.

On a phone, tap **☰** in the upper left to open **Files**. On a wider screen, the file tree sits beside the editor. Choose **Open Folder** to add a folder from the system picker. Tap its name to expand it, then tap a file to open it. Slate remembers granted folders across launches. To find the parent of an open file, choose **Show in Folder**. If the file was opened individually and Slate needs permission to browse its siblings, select the containing folder in the picker.

Android and Apple devices keep directory names and file metadata in a private SQLite cache. The first visit to a large folder depends on how quickly its storage provider supplies the listing. Once indexed, Slate can reopen the folder, turn pages, and search filenames without listing it again. Use **Refresh** to pick up changes from another app. Choose **Contents** to search saved text on demand. Audio recordings stay discoverable by name and are skipped during text searches.

Use **New File** in the sidebar to create a named file in a writable folder. On GTK, select the destination folder first. Existing files are preserved if the name is already in use. On Android, tap **⋮** beside a filename and choose **Delete file**. On iPhone or iPad, touch and hold the filename and choose **Delete File**. On the GTK desktop, select the file and click the sidebar trash button. Confirm the filename to remove it from storage. Cancel keeps the file and any open edits.

The Apple app opens 64 KiB pages. Android uses 32 KiB for source and 128 KiB for preview. Both load the offline Markdown preview on demand and preserve the rest of the file when editing a page. Formatting constructs that cross a page boundary can render independently on each side. Document providers can require a local copy when a file cannot be read at arbitrary offsets.

On Android, open `.md`, `.html`, `.csv`, `.jpg`/`.jpeg`, or `.png` files directly in Preview. Markdown previews support interactive checklists, tap-to-edit inline blocks, local relative images and links within granted folders, and Mermaid diagrams (starting at 100% with touch drag, pinch, zoom buttons and **Fit**). HTML Preview renders saved and unsaved content up to 16 MiB offline, loading linked stylesheets, images and fonts from folders granted via **Open folder**. CSV previews use the shared native C++20 indexer for virtualized 2D scrolling, pinned headers, resizable/auto-fit columns, and cell or row copy, with **Source**/**Preview** toggling for raw edits. Image previews decode JPEG (with EXIF orientation) and PNG (with transparency checkerboard) on demand with pinch zoom up to 1600%, pan, **Fit**, and **100%**.

## GTK desktop build

The GTK edition on Linux and macOS requires GTK 3.24, Pango 1.50 or later, librsvg 2.52 or later, libjpeg, libpng, and SQLite 3. On Debian or Ubuntu, install the development tools and headers.

```sh
sudo apt install build-essential cmake pkg-config libgtk-3-dev libsqlite3-dev libwebkit2gtk-4.1-dev librsvg2-dev libjpeg-dev libpng-dev
```

On macOS, install the Xcode command-line tools and the GTK dependency through Homebrew. [Homebrew GTK 3 formula](https://formulae.brew.sh/formula/gtk%2B3)

```sh
xcode-select --install  # if the command-line tools are missing
brew install cmake pkgconf gtk+3 librsvg jpeg-turbo libpng
```

Build and run from this directory. The default build is optimized.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/slate .            # browse this directory
./build/slate README.md    # read or edit Markdown
```

Install Slate and its Mermaid renderer for your user account. The second command downloads the platform-specific Merman CLI and verifies its SHA-256 checksum. On Linux the first command also installs the **Slate** desktop launcher.

```sh
cmake --install build --prefix "$HOME/.local"
sh packaging/install-mermaid.sh
```

## Editing and search

| Action | Shortcut or gesture |
| --- | --- |
| Open file / open folder | Ctrl+O / Ctrl+Shift+O |
| New file / save / save as | Ctrl+N / Ctrl+S / Ctrl+Shift+S |
| Find a file by name or relative path | Ctrl+P |
| Find exact text in files on disk | Ctrl+Shift+F |
| Go back / forward in file history | Alt+Left / Alt+Right |
| Previous / next open tab | Ctrl+Page Up / Ctrl+Page Down |
| Close the current tab | Ctrl+F4 |
| Select / extend selection / select a word | Drag / Shift+click / double-click |
| Copy / cut / paste / select all | Ctrl+C / Ctrl+X / Ctrl+V / Ctrl+A |
| Undo / redo | Ctrl+Z / Ctrl+Shift+Z |
| Toggle Source / Preview | Ctrl+Shift+M |
| Jump to the start / end of the document | Ctrl+Home / Ctrl+End |
| Close the window | Ctrl+W |

Right-click a selection for the edit menu. Use Command for the primary shortcuts on macOS. In the sidebar, press Enter to open the first search result or click a result to select it. Content hits select the matching bytes. Escape in the search field clears the query and restores the directory tree. Use the refresh button to pick up filesystem changes.

Click or tap **←** to reopen the previous file and **→** to move forward. Select a filename tab to jump directly to it. Opening a different file after going back starts a new forward path. The apps store file references and positions in SQLite and reopen files on demand. History survives restarts and has no preset visit limit. On GTK, history belongs to each workspace. If two windows open the same workspace simultaneously, the second keeps its own temporary history.

Open **Edit → Appearance…** with **Ctrl+,** on Linux or **Command+,** on macOS. Choose Dark or Light and adjust the document background, panels, text, secondary text, accents, or code color. Changes preview immediately. **Save** remembers the colors for each mode, and **Cancel** restores the previous appearance.

## Markdown

Open a `.md` or `.markdown` file to read it. Use **Source** to edit and **Preview** to see the current unsaved text. Both controls sit on the tab strip. Choosing a content-search result opens Source with the matching bytes selected.

The native preview renders headings, nested lists, block quotes, code blocks and spans, emphasis, links, images, thematic breaks, tables, strikethrough, and task lists. Relative Markdown links open in Slate, and heading links jump within the rendered page. Local PNG and JPEG images render inline within decode and display budgets. Other images show their alternative text. Raw HTML appears as source. The C parser is bundled with its license, so building the preview needs no network download. [MD4C](https://github.com/mity/md4c)

Ordinary documents render in full. Files over 1 MiB and unusually dense or long-line inputs use **Previous page** and **Next page** controls to bound memory and layout time. Source mode always covers the entire file. Switching from Source to Preview opens the page containing the caret. A page is parsed independently, so a fence, reference definition, or heading on another page may affect formatting at the boundary.

### Tables and Mermaid diagrams

Tables have aligned columns, grid lines, a shaded header, selectable text, and wrapping within cells. Wide tables scroll horizontally. Mermaid diagrams use a transparent canvas and follow the active palette. Use a fenced block labeled `mermaid` to embed a diagram.

On GTK, diagrams start at 100% in a full-width viewport and stay sharp as you zoom. Use **−**, **+**, or **Ctrl+scroll** to zoom. Click and drag to move the diagram, or focus it and use the arrow keys. **Fit** scales the diagram to the viewport width, and the percentage button resets zoom and pan.

```mermaid
flowchart LR
    A[Markdown source] --> B[Parse document]
    B --> C[Lay out tables]
    B --> D[Render diagrams]
```

To render diagrams, install [Merman CLI 0.11.0](https://github.com/Latias94/merman/releases/tag/v0.11.0) for Linux or macOS. Slate looks for `merman-cli` on your path. Set `SLATE_MERMAN` to use a particular executable. The native helper renders SVG offline while the surrounding text is already available. It exits after each diagram, and Slate caches the resulting vector drawings by their source and SVG size. If the renderer is unavailable or the Mermaid syntax is invalid, expand the diagram in Preview to read or copy its source.

## HTML on Linux

Open an `.html` or `.htm` file to preview it. Use **Source** to edit and **Preview** to render your current edits. The preview supports local stylesheets, images, fonts, and links to other HTML files. It works offline with JavaScript and form submissions disabled. Files larger than 16 MiB can be edited in Source.

Slate loads the system WebKitGTK library on demand when you first open an HTML preview. Saved files load asynchronously from disk. Switching between Source and Preview reuses the rendered page while the source is unchanged. Press **Ctrl+R** in Preview to reload the file and assets from disk. When you switch to a different file type, Slate drops the page and releases the HTML view after ten seconds away.

## CSV tables and images

Open a `.csv` file to view it as a native table with pinned column headers, a row-number gutter, alternating row shading, numeric column right-alignment, resizable columns (double-click a header divider to auto-fit), hover tooltips for truncated cells, and cell or rectangular-range copy (`Ctrl+C` copies plain text for a single cell or TSV for a range). Use **Source** or **Ctrl+Shift+M** to edit raw CSV text and switch back to **Preview** to inspect unsaved edits.

Files up to 128 MiB are indexed asynchronously in a cancellable background worker using SIMD (AVX-512BW / AVX2 + PCLMULQDQ on x86-64, with SSE2 and scalar fallbacks) and a sparse checkpoint table capped at 256 KiB. Larger multi-gigabyte CSVs stay O(1) to open and scroll using byte-offset virtualization, showing hexadecimal byte addresses in the gutter beyond the indexed prefix.

Open a `.jpg`, `.jpeg`, or `.png` file to preview it directly without loading binary bytes into the source editor. Small images open at 100%; larger images fit to the viewport. Use **−**, **+**, **Ctrl+scroll**, or **+/−** to zoom (up to 1600% with crisp nearest-neighbor pixels above 200%), **Fit** (**F**) to fit the window, **100%** (**0**) for actual size, and drag, scroll, or arrow keys to pan. JPEG previews respect EXIF orientation (1–8), and PNGs with transparency draw a theme-aware checkerboard behind the image bounds.

## Architecture and memory

| Component | Design |
| --- | --- |
| Document storage | One open file descriptor and a 64-bit AVL piece tree. Leaves reference offsets into the original file or reference-counted 64 KiB edit blocks. Splitting and joining pieces changes the logical text without shifting the file suffix. Contiguous typing coalesces. Unreferenced edit blocks are released. |
| Disk reads | Positional reads with a lazy eight-slot, 64 KiB page cache for small requests. Large reads go directly to the caller's buffer. Opening a document needs metadata and one tree leaf. |
| Viewport | Cairo draws the selection, caret, gutter, and visible Pango layouts. The scrollbar uses byte offsets. Distant seeks show hexadecimal byte addresses in the gutter until a line number is known. The viewport splits very long physical lines into bounded display segments. |
| Markdown preview | A cancellable worker reads a shared document snapshot, parses Markdown, prepares style runs, and decodes bounded local images. GTK displays native selectable text using a fixed set of reusable tags. Plain-text editing initializes no preview widgets. Mermaid blocks launch a short-lived native renderer only on a cache miss. |
| CSV preview | Virtualized Cairo canvas drawing only visible rows and binary-searched visible columns directly onto the window surface. A reusable flat row arena parses visible rows without steady-state allocations; pure ASCII cells render via a single batched `cairo_show_glyphs` call with Pango fallback for UTF-8 and RTL text. A cancellable SIMD indexer maintains at most 16,384 sparse checkpoints (256 KiB cap) and seamlessly transitions to byte-offset scrolling on multi-gigabyte files. |
| Image preview | Streaming 64 KiB `Document` readers feed `libjpeg` (`JCS_EXT_BGRX` + aspect-fitted `M/8` DCT scaling) and `libpng` (1-scanline streaming with fused AVX2/SSE2 premultiplication and SSE2 area-averaging box downsampling) directly into `mmap`-backed Cairo surfaces without `GdkPixbuf` copies. Oversized images decode a viewport-sized overview first and refine zoomed regions on demand via `jpeg_skip_scanlines`/`jpeg_crop_scanline` or streaming PNG ROI reads. Switching away releases all surfaces immediately via `munmap`. |
| Directory browser | The GTK browser reads expanded folders in pages of 128 entries, sorts each page, and releases the rows on collapse. Android and Apple editions also keep an on-disk directory index for repeat visits. |
| Search | A cancellable worker uses native directory entries, checks metadata when the filesystem omits the entry type, skips symlinks, and returns up to 200 results. It opens content candidates relative to their directory descriptor. Filename matching uses ASCII case folding on relative paths. Content matching scans 256 KiB blocks with overlap for boundary matches. It uses native `memmem` on Linux and Android. On Apple platforms, where `memmem` is about ten times slower, a NEON or SSE2 scan compares the query's first and last bytes 16 positions at a time and falls back to `memmem` for repetitive text. Supported filesystems let the scanner skip sparse holes for text queries. |
| Save | A worker takes a shared snapshot, streams the edited bytes to a sibling temporary file, flushes it, checks for external changes, and renames it over the destination. Edits pause until the save completes. Existing targets retain their ordinary permission bits. New files start private (0600). |

The document engine uses memory proportional to the live edit blocks, piece metadata, and bounded read caches. The UI also uses memory for visible text, explicitly expanded tree pages, clipboard data, and history. A cold content search must read the matching scope from storage. Saving a changed dense file needs time and temporary disk space proportional to the output size.

Undo retains up to 8 MiB of edit records. An edit larger than that budget clears the history. Clipboard operations accept up to 16 MiB of UTF-8 text per transfer. GTK may receive a larger external paste before Slate can reject it. Workspace searches read the saved bytes on disk, so save current edits to include them in results. Atomic replacement creates a new inode. Extended attributes, ACLs, and hard-link relationships are lost on replacement.

## Verification

```sh
ctest --test-dir build --output-on-failure
cmake --build build --target slate_bench
./build/slate_bench
```

The benchmark creates and removes a temporary 1 GiB dense log file and 50,000 directory entries. Pass a size in GiB to change the workload, for example `./build/slate_bench 5`. Allow about 2.1 GiB of free disk space for the default workload, or just over twice the requested file size. It reports warm-cache timings and peak resident memory for the standalone engine process.

Tests cover randomized document edits, snapshot saves, modified files on disk, UTF-8 and CRLF segment boundaries, 64-bit offsets, and sparse files over 5 GiB. On Linux, install `xvfb`, `xauth`, `xdotool`, and Python 3 before configuring to include an end-to-end desktop test. It copies rendered text through the menu, switches to Source, types into the window, opens search results, and edits and saves beyond 5 GiB. Renderer tests exercise semantic tags, images, links, current edits, cancellation, and the final page of a file beyond 5 GiB.

## Measured performance

Release build, Clang 18, Ryzen 9 9950X3D, Linux x86-64, NVMe/ext4. These are single warm-cache runs. The GUI test used GTK 3.24.41 on Xvfb. RSS includes the process's resident shared-library pages and excludes the filesystem page cache.

| Workload | Result |
| --- | ---: |
| Launch window on 5 GiB dense log, with 50,000 other files in the folder | 92 ms to mapped window |
| Peak GUI RSS after opening the dense log and jumping to EOF | 41.2 MiB |
| Peak GUI RSS for a 5 GiB sparse file with a single very long line | 42.2 MiB |
| Engine open and first 16 KiB read, dense 5 GiB log | 0.053 ms |
| 10,000 one-byte inserts at scattered offsets | 9.6 ms total |
| Complete filename search over 50,000 entries | 6.0 ms |
| Content search finding a literal at the end of a dense 5 GiB log | 294 ms |
| Atomic save of the edited dense 5 GiB log | 1.52 s |
| Peak RSS in the standalone storage/search benchmark | 8.4 MiB |

Reproduce the engine and desktop workloads with the commands below. The window measurement launches each file in a fresh process and samples its Linux peak RSS after a jump to EOF.

```sh
./build/slate_bench 5
xvfb-run -a python3 benchmarks/window_memory.py build/slate
```

## Rendering and interaction benchmarks

The following measurements use the same Linux machine and a warm filesystem cache. The preview benchmark starts with its GTK window mapped. **First paint** measures the first draw containing formatted text. **Ready** measures completion of text and style insertion for the displayed document or page. The values are medians of seven loads per fixture. RSS is the peak for the standalone preview harness including GTK.

| Markdown source | First paint | Ready | Peak RSS |
| --- | ---: | ---: | ---: |
| 8 KiB formatted guide, entire document | 16.5 ms | 1.1 ms | 35.0 MiB |
| 512 KiB table- and list-heavy manual, displayed page | 12.5 ms | 17.3 ms | 36.1 MiB |
| 1 MiB of short emphasized list items, displayed page | 16.3 ms | 1.9 ms | 33.9 MiB |
| 1,000 KiB unbroken line, displayed page | 15.2 ms | 1.0 ms | 33.3 MiB |
| 5 GiB sparse Markdown, alternating first and last pages | 17.5 ms | 0.8 ms | 35.2 MiB |

Releasing a displayed page took under 1 ms on these fixtures. None contained Mermaid diagrams. For diagrams, the native renderer uses additional memory until it exits. The full desktop process peaked at 42.0 MiB when opening a small Markdown file in a folder with 50,000 entries.

For source editing, a warm one-row scroll beyond offset 5 GiB with 768-byte rows took 0.42 ms to lay out and paint (0.45 ms at p95). Reusing already-shaped rows reduced this from 2.20 ms. A second ASCII shaping experiment gained under 2% in painted frames and was dropped. Filename search across a nested 50,000-file fixture fell from 55.4 to 5.7 ms after eliminating per-file metadata calls on ext4. A subsequent substring-matching experiment yielded little further improvement.

For CSV previews, SIMD record indexing scans dense 16–128 MiB CSVs at 8–12 GB/s (within ~20% of kernel `pread` speed; 6–7.6 GB/s on heavy RFC 4180 quoted multiline files) and parses a 30-row viewport in 1.4–2.4 µs. Batched ASCII Cairo glyph drawing cuts 1-row scroll frames from 2.14 ms (Pango fallback) to 0.24–0.46 ms while keeping full-app RSS on a 60,000-row CSV at 49.3 MiB (only +2.1 MiB over plain text). An offscreen software scroll-blit surface reduced offscreen paint time to 0.10 ms but added 6.3 MiB of X11 SHM and buffer RSS and was dropped in favor of direct batched glyph draws.

For JPEG and PNG previews, direct streaming decode into `mmap`-backed Cairo surfaces is 1.2–2.8× faster than `gdk-pixbuf` while cutting peak memory by 3–35× (e.g., +5.5 MiB peak HWM vs +190.3 MiB for a 48 MP RGBA PNG, with only 1.2–1.4% CPU overhead above raw `libpng` inflate+unfilter). Zooming to 100% on a 75 MP JPEG decodes the visible 1280×800 region in ~37 ms (+5.2 MiB HWM) and paints at 65 µs/frame.

```sh
cmake --build build --target slate_preview_bench slate_markdown_bench slate_scroll_bench slate_csv_bench slate_image_bench
./build/slate_markdown_bench
xvfb-run -a ./build/slate_scroll_bench
xvfb-run -a ./build/slate_preview_bench guide 7
xvfb-run -a ./build/slate_csv_bench
xvfb-run -a ./build/slate_image_bench
```

The preview benchmark also accepts `manual`, `dense`, `line`, and `sparse`. On a graphical macOS session, run the GTK benchmarks directly.
