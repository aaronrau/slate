#include "mermaid_renderer.hpp"
#include "theme.hpp"

#include <gio/gio.h>
#include <gio/gunixinputstream.h>
#include <glib.h>
#include <librsvg/rsvg.h>

#if SLATE_HAVE_FONTCONFIG
#include <fontconfig/fontconfig.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fcntl.h>
#include <initializer_list>
#include <list>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace slate {
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
constexpr std::size_t max_output = 2 * 1024 * 1024;
constexpr std::size_t cache_bytes = 4 * 1024 * 1024;
constexpr double max_dimension = 32768;

template<class T> using GObjectPtr = std::unique_ptr<T, decltype(&g_object_unref)>;
using GString = std::unique_ptr<char, decltype(&g_free)>;

std::string renderer_path() {
    if (const auto* override = g_getenv("SLATE_MERMAN"); override && *override) {
        const GString path(g_find_program_in_path(override), &g_free);
        return path ? std::string(path.get()) : std::string{};
    }
    const GString path(g_find_program_in_path("merman-cli"), &g_free);
    if (path) return path.get();
    for (auto candidate : {fs::path(g_get_home_dir()) / ".local/bin/merman-cli",
                           fs::path("/opt/homebrew/bin/merman-cli"), fs::path("/usr/local/bin/merman-cli")})
        if (access(candidate.c_str(), X_OK) == 0) return candidate.string();
    return {};
}

#if SLATE_HAVE_FONTCONFIG
std::string font_file(const char* family, int weight) {
    using PatternPtr = std::unique_ptr<FcPattern, decltype(&FcPatternDestroy)>;
    PatternPtr query(FcNameParse(reinterpret_cast<const FcChar8*>(family)), &FcPatternDestroy);
    if (!query) return {};
    FcPatternAddInteger(query.get(), FC_WEIGHT, weight);
    FcConfigSubstitute(nullptr, query.get(), FcMatchPattern);
    FcDefaultSubstitute(query.get());
    FcResult result;
    PatternPtr match(FcFontMatch(nullptr, query.get(), &result), &FcPatternDestroy);
    FcChar8* file = nullptr;
    if (match && FcPatternGetString(match.get(), FC_FILE, 0, &file) == FcResultMatch)
        return reinterpret_cast<const char*>(file);
    return {};
}
#endif

std::vector<std::string> default_fonts() {
    std::vector<std::string> fonts;
#if SLATE_HAVE_FONTCONFIG
    // Explicit font files skip a system-wide discovery pass in each short-lived
    // render. Use the full system catalog for styled or non-ASCII diagrams.
    for (const auto& [family, weight] : std::array{
        std::pair{"Recursive Variable,Arial,sans-serif", FC_WEIGHT_REGULAR},
        std::pair{"Recursive Variable,Arial,sans-serif", FC_WEIGHT_BOLD},
        std::pair{"monospace", FC_WEIGHT_REGULAR},
        std::pair{"serif", FC_WEIGHT_REGULAR}}) {
        auto file = font_file(family, weight);
        if (!file.empty() && std::find(fonts.begin(), fonts.end(), file) == fonts.end())
            fonts.push_back(std::move(file));
    }
#endif
    return fonts;
}

bool uses_default_fonts(std::string_view source) {
    if (std::any_of(source.begin(), source.end(), [](unsigned char c) { return c > 127; })) return false;
    const GString lower(g_ascii_strdown(source.data(), source.size()), &g_free);
    const std::string_view text(lower.get());
    const auto first = text.find_first_not_of(" \t\r\n");
    return first == text.npos ||
        (!text.substr(first).starts_with("---") &&
         text.find("%%{") == text.npos && text.find("font") == text.npos);
}

// The source is at most 16 KiB. Fill a local socket before launching the child
// to avoid an extra writer thread and to deliver EOF without a temp file.
int source_socket(std::string_view source) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) return -1;
    auto fail = [&] { close(pair[0]); close(pair[1]); return -1; };
    if (fcntl(pair[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(pair[1], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(pair[0], F_SETFL, O_NONBLOCK) < 0)
        return fail();
    while (!source.empty()) {
        const auto count = send(pair[0], source.data(), source.size(), 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return fail();
        source.remove_prefix(count);
    }
    close(pair[0]);
    return pair[1];
}

struct Output {
    std::vector<guint8> svg;
    MermaidStatus status = MermaidStatus::Unavailable;
};

bool same_diagram_colors(const Palette& a, const Palette& b) {
    return a.dark == b.dark && a.background == b.background && a.surface == b.surface &&
           a.raised == b.raised && a.selection == b.selection && a.text == b.text &&
           a.accent == b.accent && a.muted == b.muted;
}

// Merman's editor presets paint their own full-canvas background. Its native
// Mermaid variables color the diagram while leaving the PNG canvas transparent.
std::string diagram_config(const Palette& p) {
    std::string json = p.dark ? R"({"look":"classic","theme":"dark","themeVariables":{"darkMode":true)"
                              : R"({"look":"classic","theme":"default","themeVariables":{"darkMode":false)";
    auto colors = [&](const std::string& color, std::initializer_list<const char*> names) {
        for (const auto* name : names)
            json += ",\"" + std::string(name) + "\":\"" + color + "\"";
    };
    colors(p.background, {"background"});
    colors(p.raised, {"primaryColor", "mainBkg", "actorBkg", "labelBoxBkg", "stateBkg"});
    colors(p.surface, {"secondaryColor", "clusterBkg", "edgeLabelBackground"});
    colors(p.selection, {"tertiaryColor", "noteBkgColor"});
    colors(p.text, {"textColor", "titleColor", "primaryTextColor", "secondaryTextColor",
                    "tertiaryTextColor", "nodeTextColor", "actorTextColor", "signalTextColor",
                    "labelTextColor", "loopTextColor", "noteTextColor", "pieTitleTextColor",
                    "pieLegendTextColor"});
    colors(p.accent, {"primaryBorderColor", "secondaryBorderColor", "tertiaryBorderColor",
                      "nodeBorder", "stateBorder", "clusterBorder", "actorBorder", "noteBorderColor"});
    colors(p.muted, {"lineColor", "defaultLinkColor", "transitionColor", "actorLineColor",
                     "signalColor", "pieStrokeColor", "pieOuterStrokeColor"});
    json += R"(,"gantt":{"axisColor":")" + p.muted + R"("},"wardley":{"backgroundColor":"transparent"})";
    json += R"(,"xyChart":{"backgroundColor":"transparent")";
    colors(p.text, {"titleColor", "xAxisTitleColor", "yAxisTitleColor", "xAxisLabelColor", "yAxisLabelColor"});
    colors(p.muted, {"xAxisLineColor", "yAxisLineColor", "xAxisTickColor", "yAxisTickColor"});
    return json + "}}}";
}

// The CLI requires a regular file for configuration. Each worker owns one
// private file and rewrites it only when a cache miss needs another palette.
struct ConfigFile {
    GString path{nullptr, &g_free};
    std::optional<Palette> palette;
    ~ConfigFile() { if (path) unlink(path.get()); }

    bool apply(const Palette& p) {
        if (palette && same_diagram_colors(*palette, p)) return true;
        if (!path) {
            char* name = nullptr;
            const auto fd = g_file_open_tmp("slate-mermaid-XXXXXX", &name, nullptr);
            if (fd == -1) return false;
            close(fd);
            path.reset(name);
        }
        const auto data = diagram_config(p);
        palette.reset();
        if (!g_file_set_contents_full(path.get(), data.c_str(), data.size(), G_FILE_SET_CONTENTS_NONE,
                                      0600, nullptr)) return false;
        palette = p;
        return true;
    }
};

Output run_renderer(const std::string& executable, std::string_view source,
                    const char* config, const std::vector<std::string>* fonts, const std::function<bool()>& cancelled) {
    if (cancelled()) return {{}, MermaidStatus::Cancelled};
    const int input_fd = source_socket(source);
    if (input_fd < 0) return {};
    GObjectPtr<GSubprocessLauncher> launcher(
        g_subprocess_launcher_new(GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE)),
        &g_object_unref);
    g_subprocess_launcher_take_stdin_fd(launcher.get(), input_fd);
    std::vector<const char*> args{
        executable.c_str(), "render", "-", "-f", "svg", "--svg-pipeline", "resvg-safe",
        "-o", "-", "-q", "-b", "transparent", "-c", config,
        "--font-system", fonts ? "off" : "platform",
        "--resource-profile", "constrained", "--operation-timeout-ms", "1500"
    };
    if (fonts) for (const auto& font : *fonts) {
        args.push_back("--font-file");
        args.push_back(font.c_str());
    }
    args.push_back(nullptr);
    const GObjectPtr<GSubprocess> process(g_subprocess_launcher_spawnv(launcher.get(), args.data(), nullptr),
                                         &g_object_unref);
    launcher.reset();
    if (!process) return {};
    struct Stop {
        GSubprocess* process;
        ~Stop() {
            g_subprocess_force_exit(process);
            g_subprocess_wait(process, nullptr, nullptr);
        }
    } stop{process.get()};

    auto* stream = g_subprocess_get_stdout_pipe(process.get());
    pollfd descriptor{g_unix_input_stream_get_fd(G_UNIX_INPUT_STREAM(stream)), POLLIN, 0};
    const auto deadline = Clock::now() + 2s;
    Output output;
    while (Clock::now() < deadline) {
        if (cancelled()) return {{}, MermaidStatus::Cancelled};
        const auto available = poll(&descriptor, 1, 20);
        if (available < 0 && errno == EINTR) continue;
        if (available < 0) return {};
        if (!available) continue;
        std::array<guint8, 8192> buffer;
        const auto count = read(descriptor.fd, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return {};
        if (!count) {
            output.status = output.svg.empty() ? MermaidStatus::Invalid : MermaidStatus::Ready;
            return output;
        }
        if (output.svg.size() + count > max_output) return {{}, MermaidStatus::Invalid};
        output.svg.insert(output.svg.end(), buffer.data(), buffer.data() + count);
    }
    return {{}, MermaidStatus::Invalid};
}

MermaidImage load_svg(const std::vector<guint8>& bytes) {
    // With no base URI, librsvg cannot resolve external files or network resources.
    std::shared_ptr<RsvgHandle> svg(rsvg_handle_new_from_data(bytes.data(), bytes.size(), nullptr),
                                    [](RsvgHandle* handle) { if (handle) g_object_unref(handle); });
    if (!svg) return {};
    rsvg_handle_set_dpi(svg.get(), 96);
    double width, height;
    if (!rsvg_handle_get_intrinsic_size_in_pixels(svg.get(), &width, &height)) {
        gboolean has_view_box;
        RsvgRectangle view_box;
        rsvg_handle_get_intrinsic_dimensions(svg.get(), nullptr, nullptr, nullptr, nullptr, &has_view_box, &view_box);
        if (!has_view_box) return {};
        width = view_box.width;
        height = view_box.height;
    }
    if (!(width >= 1 && height >= 1 && width <= max_dimension && height <= max_dimension)) return {};
    return std::make_shared<MermaidDrawing>(width, height, std::move(svg));
}
} // namespace

bool MermaidDrawing::draw(cairo_t* cr) const {
    const RsvgRectangle viewport{0, 0, width, height};
    return rsvg_handle_render_document(svg.get(), cr, &viewport, nullptr);
}

bool mermaid_renderer_available() { return !renderer_path().empty(); }

struct MermaidRenderer::Impl {
    struct Entry { std::string source; Palette palette; MermaidResult result; std::size_t bytes; };
    std::list<Entry> cache;
    std::size_t total = 0;
    std::string executable = renderer_path();
    std::optional<std::vector<std::string>> font_files;
    ConfigFile config;
};

MermaidRenderer::MermaidRenderer() : impl_(std::make_unique<Impl>()) {}
MermaidRenderer::~MermaidRenderer() = default;

MermaidResult MermaidRenderer::render(std::string_view source, const Palette& palette,
                                      const std::function<bool()>& cancelled) {
    if (cancelled()) return {{}, MermaidStatus::Cancelled};
    if (source.empty() || source.size() > max_mermaid_source) return {{}, MermaidStatus::Invalid};
    auto& state = *impl_;
    const auto hit = std::find_if(state.cache.begin(), state.cache.end(), [&](const auto& entry) {
        return entry.source == source && same_diagram_colors(entry.palette, palette);
    });
    if (hit != state.cache.end()) {
        state.cache.splice(state.cache.begin(), state.cache, hit);
        return state.cache.front().result;
    }
    if (state.executable.empty() || !state.config.apply(palette)) return {};
    const std::vector<std::string>* fonts = nullptr;
    if (uses_default_fonts(source)) {
        if (!state.font_files) state.font_files = default_fonts();
        if (!state.font_files->empty()) fonts = &*state.font_files;
    }
    auto output = run_renderer(state.executable, source, state.config.path.get(), fonts, cancelled);
    MermaidResult result{{}, output.status};
    if (output.status == MermaidStatus::Ready) {
        result.image = load_svg(output.svg);
        if (!result.image) return {{}, MermaidStatus::Invalid};
    } else if (output.status != MermaidStatus::Invalid) return result;
    const auto size = source.size() + output.svg.size();
    while (state.total + size > cache_bytes || state.cache.size() >= 24) {
        state.total -= state.cache.back().bytes;
        state.cache.pop_back();
    }
    state.cache.push_front({std::string(source), palette, result, size});
    state.total += size;
    return result;
}

} // namespace slate
