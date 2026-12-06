//   bromaida-layoutcheck --version 2.2091 --platform android64 --sizes <file>
//                        [--bindings <folder>] [--data <folder>] `--instantiate <file> --stl <flavor> --platform <p>`
#include <clang-c/Index.h>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <bromaida/broma/broma_io.hpp>
#include <bromaida/typegen/bundle.hpp>
#include <bromaida/typegen/class_graph.hpp>
#include <bromaida/typegen/codegen.hpp>
#include <bromaida/typegen/profile.hpp>

using namespace bromaida;

static constexpr int kSkipped = 77;

[[noreturn]] static void fail(std::string_view message) {
    fmt::println(stderr, "bromaida-layoutcheck: {}", message);
    std::exit(1);
}

static std::string to_string(CXString clang_string) {
    std::string text = clang_getCString(clang_string) ? clang_getCString(clang_string) : "";
    clang_disposeString(clang_string);
    return text;
}

static std::string target_of(Platform platform) {
    switch (platform) {
        case Platform::Windows: return "x86_64-pc-windows-msvc";
        case Platform::MacIntel: return "x86_64-apple-macos";
        case Platform::MacArm: return "arm64-apple-macos";
        case Platform::iOS: return "arm64-apple-ios";
        case Platform::Android64: return "aarch64-linux-android";
        case Platform::Android32: return "armv7-linux-androideabi";
    }
    return {};
}

struct Options {
    std::string version;
    std::string platform;
    Path sizes;
    Path bindings;
    Path data = BROMAIDA_DATA_DIR;
    Path instantiate;
    std::string stl;
};

static Options read_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        std::string_view const arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) fail(fmt::format("{} needs a value", arg));
            return argv[++i];
        };
        if (arg == "--version")
            options.version = value();
        else if (arg == "--platform")
            options.platform = value();
        else if (arg == "--sizes")
            options.sizes = Path{value()};
        else if (arg == "--bindings")
            options.bindings = Path{value()};
        else if (arg == "--data")
            options.data = Path{value()};
        else if (arg == "--instantiate")
            options.instantiate = Path{value()};
        else if (arg == "--stl")
            options.stl = value();
        else
            fail(fmt::format("unknown option {}", arg));
    }
    if (!options.instantiate.string().empty()) return options;
    if (options.platform.empty() || options.sizes.string().empty()) fail("--platform and --sizes are required");
    if (options.bindings.string().empty()) {
        char const* const bindings_root = std::getenv("BROMAIDA_TEST_BINDINGS");
        if (bindings_root == nullptr || options.version.empty()) {
            fmt::println("skipped: set BROMAIDA_TEST_BINDINGS (and give --version) or pass --bindings");
            std::exit(kSkipped);
        }
        options.bindings = Path{bindings_root} / options.version;
    }
    return options;
}

static CXChildVisitResult collect(CXCursor cursor, CXCursor, CXClientData client_data) {
    auto& sizes_by_name = *static_cast<std::map<std::string, long long>*>(client_data);
    auto const cursor_kind = clang_getCursorKind(cursor);
    if (cursor_kind == CXCursor_Namespace) return CXChildVisit_Recurse;
    if ((cursor_kind == CXCursor_ClassDecl || cursor_kind == CXCursor_StructDecl) && clang_isCursorDefinition(cursor)) {
        std::string name = to_string(clang_getCursorSpelling(cursor));
        for (auto parent = clang_getCursorSemanticParent(cursor); clang_getCursorKind(parent) == CXCursor_Namespace;
             parent = clang_getCursorSemanticParent(parent)) {
            name = to_string(clang_getCursorSpelling(parent)) + "::" + name;
        }
        auto const byte_size = clang_Type_getSizeOf(clang_getCursorType(cursor));
        if (byte_size >= 0) sizes_by_name.emplace(std::move(name), byte_size);
    }
    return CXChildVisit_Continue;
}

static int instantiate(Options const& options, Platform platform) {
    if (options.stl.empty()) fail("--instantiate needs --stl <flavor>");
    auto const triple = target_of(platform);
    auto const stl_dir = (options.data / "stl" / options.stl).string();
    std::vector<std::string> clang_args{"-x",       "c++",       "-std=c++17",     "-target",
                                        triple,     "-nostdlib", "-nostdinc",      "-nostdinc++",
                                        "-isystem", stl_dir,     "-ferror-limit=0"};
    std::vector<char const*> raw_args;
    for (auto const& arg : clang_args)
        raw_args.push_back(arg.c_str());

    CXIndex clang_index = clang_createIndex(0, 0);
    CXTranslationUnit translation_unit = nullptr;
    auto const parse_status = clang_parseTranslationUnit2(
        clang_index, options.instantiate.c_str(), raw_args.data(), static_cast<int>(raw_args.size()), nullptr, 0,
        CXTranslationUnit_KeepGoing, &translation_unit);
    if (parse_status != CXError_Success || !translation_unit) fail("libclang could not parse the file");

    unsigned error_count = 0;
    for (unsigned diagnostic_index = 0, diagnostic_count = clang_getNumDiagnostics(translation_unit);
         diagnostic_index < diagnostic_count; ++diagnostic_index) {
        CXDiagnostic diagnostic = clang_getDiagnostic(translation_unit, diagnostic_index);
        if (clang_getDiagnosticSeverity(diagnostic) >= CXDiagnostic_Error) {
            if (error_count++ < 8) fmt::println("  {}", to_string(clang_formatDiagnostic(diagnostic, 0)));
        }
        clang_disposeDiagnostic(diagnostic);
    }
    clang_disposeTranslationUnit(translation_unit);
    clang_disposeIndex(clang_index);
    fmt::println("STL flavor {} ({}): {} error(s) instantiating the stand-ins", options.stl, triple, error_count);
    return error_count == 0 ? 0 : 1;
}

int main(int argc, char** argv) {
    auto const options = read_options(argc, argv);
    auto const platform = platform_from_string(options.platform);
    if (!platform) fail(fmt::format("unknown platform '{}'", options.platform));
    if (!options.instantiate.string().empty()) return instantiate(options, *platform);

    auto folder_result = load_broma_folder(options.bindings);
    if (folder_result.isErr()) fail(folder_result.unwrapErr());
    auto broma_folder = std::move(folder_result).unwrap();

    auto profiles = load_profiles(options.data / "profiles");
    auto version = GdVersion::guess(options.bindings);
    Profile const* profile = version ? select_profile(profiles.profiles, *version) : nullptr;
    if (!profile) fail("no profile for these bindings");
    auto bundle = load_bundle(options.data / "sdk" / profile->sdk);
    if (bundle.isErr()) fail(bundle.unwrapErr());
    auto flavor_choice = resolve_flavor(*profile, *platform, options.data / "stl");
    if (flavor_choice.flavor.isErr()) fail(flavor_choice.flavor.unwrapErr());
    auto const flavor = std::move(flavor_choice.flavor).unwrap();

    std::vector<broma::Class const*> classes;
    std::vector<std::string> unavailable;
    for (auto const& broma_class : broma_folder.root.classes) {
        if (has_platform(broma_class.attributes.missing, *platform))
            unavailable.push_back(broma_class.name);
        else
            classes.push_back(&broma_class);
    }
    ClassGraph graph{classes, *platform};
    auto header = generate_types_header(
        CodegenInput{
            .platform = *platform,
            .classes = classes,
            .unavailable_classes = unavailable,
            .bundle = bundle.unwrap(),
            .defines = profile->defines,
            .broma_dir = options.bindings,
            .generator_version = "layoutcheck"},
        graph);

    auto const header_file = Path{std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp"} /
                             fmt::format("bromaida-layoutcheck-{}-{}.hpp", options.version, options.platform);
    if (asp::fs::write(header_file, header.text).isErr()) fail("cannot write the generated header");

    auto const triple = target_of(*platform);
    auto const stl_dir = (options.data / "stl" / flavor.manifest.name).string();
    std::vector<std::string> clang_args{"-x",        "c++",         "-std=c++17", "-target", triple,
                                        "-nostdinc", "-nostdinc++", "-isystem",   stl_dir,   "-ferror-limit=0"};
    std::vector<char const*> raw_args;
    for (auto const& arg : clang_args)
        raw_args.push_back(arg.c_str());

    CXIndex clang_index = clang_createIndex(0, 0);
    CXTranslationUnit translation_unit = nullptr;
    auto const parse_status = clang_parseTranslationUnit2(
        clang_index, header_file.c_str(), raw_args.data(), static_cast<int>(raw_args.size()), nullptr, 0,
        CXTranslationUnit_SkipFunctionBodies | CXTranslationUnit_KeepGoing, &translation_unit);
    if (parse_status != CXError_Success || !translation_unit) fail("libclang could not parse the generated header");

    std::map<std::string, long long> generated_sizes;
    clang_visitChildren(clang_getTranslationUnitCursor(translation_unit), collect, &generated_sizes);

    auto sizes_text = asp::fs::readToString(options.sizes);
    if (sizes_text.isErr()) fail(fmt::format("cannot read {}", options.sizes.string()));
    std::size_t checked_count = 0, wrong_count = 0, absent_count = 0;
    std::string sizes_content = sizes_text.unwrap();
    for (std::size_t line_start = 0; line_start < sizes_content.size();) {
        auto line_end = sizes_content.find('\n', line_start);
        auto line =
            sizes_content.substr(line_start, line_end == std::string::npos ? std::string::npos : line_end - line_start);
        line_start = line_end == std::string::npos ? sizes_content.size() : line_end + 1;
        if (line.empty() || line.front() == '#') continue;
        auto const space_index = line.find(' ');
        if (space_index == std::string::npos) continue;
        auto const class_name = line.substr(0, space_index);
        auto const expected_size = std::strtoll(line.c_str() + space_index + 1, nullptr, 10);
        ++checked_count;
        auto found = generated_sizes.find(class_name);
        if (found == generated_sizes.end()) {
            ++absent_count;
            fmt::println("  {}: not in the generated header (the game allocates {} bytes)", class_name, expected_size);
        } else if (found->second != expected_size) {
            ++wrong_count;
            fmt::println(
                "  {}: the header lays it out as {} bytes, the game allocates {}", class_name, found->second,
                expected_size);
        }
    }
    clang_disposeTranslationUnit(translation_unit);
    clang_disposeIndex(clang_index);

    fmt::println(
        "{} {} ({}, STL flavor {}): {} of {} sizes match the real binary", options.version, options.platform, triple,
        flavor.manifest.name, checked_count - wrong_count - absent_count, checked_count);
    return wrong_count + absent_count == 0 ? 0 : 1;
}
