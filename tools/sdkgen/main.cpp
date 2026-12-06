//   bromaida-sdkgen --bindings <folder of .bro files> --sdk <geode>/loader/include --out <folder>
//                   [--platform android64] [--include-dir <dependency headers>]...
#include <clang-c/Index.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <asp/detail/Function.hpp>
#include <asp/iter.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include <bromaida/broma/broma_io.hpp>
#include <bromaida/typegen/bundle.hpp>
#include <bromaida/typegen/class_graph.hpp>
#include <bromaida/typegen/codegen.hpp>
#include <bromaida/typegen/profile.hpp>
#include <bromaida/util/text.hpp>

using namespace bromaida;

static std::string to_string(CXString clang_string) {
    std::string text = clang_getCString(clang_string) ? clang_getCString(clang_string) : "";
    clang_disposeString(clang_string);
    return text;
}

template <class F>
static void visit(CXCursor parent, F&& callback) {
    clang_visitChildren(
        parent,
        [](CXCursor child, CXCursor, CXClientData callback_data) { return (*static_cast<F*>(callback_data))(child); },
        &callback);
}

static std::string_view access_name(CX_CXXAccessSpecifier access) {
    return access == CX_CXXPrivate ? "private" : access == CX_CXXProtected ? "protected" : "public";
}

static std::string trim_end(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
        text.pop_back();
    return text;
}

struct Index {
    CXIndex handle = clang_createIndex(0, 0);
    ~Index() { clang_disposeIndex(handle); }
};

struct Unit {
    CXTranslationUnit translation_unit = nullptr;
    ~Unit() {
        if (translation_unit) clang_disposeTranslationUnit(translation_unit);
    }
};

struct Diagnostic {
    unsigned line = 0;
    std::string file;
    std::string text;
};

struct Parsed {
    Unit unit;
    std::vector<Diagnostic> errors;
};

static Parsed parse(Index const& index, Path const& file, std::vector<std::string> const& args) {
    auto const raw_args = asp::iter::from(args)
                              .map([](std::string const& arg) { return arg.c_str(); })
                              .collect<std::vector<char const*>>();

    Parsed result;
    // bodies are never needed
    auto const parse_options = CXTranslationUnit_SkipFunctionBodies | CXTranslationUnit_KeepGoing;
    result.unit.translation_unit = clang_parseTranslationUnit(
        index.handle, file.c_str(), raw_args.data(), static_cast<int>(raw_args.size()), nullptr, 0, parse_options);
    if (!result.unit.translation_unit) return result;

    for (unsigned diagnostic_index = 0, diagnostic_count = clang_getNumDiagnostics(result.unit.translation_unit);
         diagnostic_index < diagnostic_count; ++diagnostic_index) {
        CXDiagnostic clang_diagnostic = clang_getDiagnostic(result.unit.translation_unit, diagnostic_index);
        if (clang_getDiagnosticSeverity(clang_diagnostic) >= CXDiagnostic_Error) {
            Diagnostic diagnostic;
            CXFile file_handle;
            unsigned line = 0;
            clang_getSpellingLocation(
                clang_getDiagnosticLocation(clang_diagnostic), &file_handle, &line, nullptr, nullptr);
            diagnostic.line = line;
            diagnostic.file = file_handle ? to_string(clang_getFileName(file_handle)) : "";
            diagnostic.text = to_string(clang_formatDiagnostic(clang_diagnostic, 0));
            result.errors.push_back(std::move(diagnostic));
        }
        clang_disposeDiagnostic(clang_diagnostic);
    }
    return result;
}

static std::string file_of(CXCursor cursor) {
    CXFile file_handle;
    clang_getSpellingLocation(clang_getCursorLocation(cursor), &file_handle, nullptr, nullptr, nullptr);
    return file_handle ? to_string(clang_getFileName(file_handle)) : "";
}

static bool is_type_decl(CXCursorKind kind) {
    return kind == CXCursor_ClassDecl || kind == CXCursor_StructDecl || kind == CXCursor_UnionDecl ||
           kind == CXCursor_EnumDecl || kind == CXCursor_TypedefDecl || kind == CXCursor_TypeAliasDecl;
}

static bool is_record(CXCursorKind kind) {
    return kind == CXCursor_ClassDecl || kind == CXCursor_StructDecl || kind == CXCursor_UnionDecl;
}

static std::optional<std::string> namespace_scoped_name(CXCursor cursor) {
    std::string name = to_string(clang_getCursorSpelling(cursor));
    if (name.empty()) return std::nullopt;

    std::vector<std::string> scopes;
    for (CXCursor parent = clang_getCursorSemanticParent(cursor); !clang_Cursor_isNull(parent);
         parent = clang_getCursorSemanticParent(parent)) {
        auto const kind = clang_getCursorKind(parent);
        if (kind == CXCursor_TranslationUnit) break;
        if (kind != CXCursor_Namespace) return std::nullopt;
        auto scope = to_string(clang_getCursorSpelling(parent));
        if (scope.empty()) return std::nullopt;
        scopes.push_back(std::move(scope));
    }
    std::ranges::reverse(scopes);
    scopes.push_back(std::move(name));
    return asp::iter::from(scopes).copied().join("::");
}

struct Decl {
    CXCursor cursor;
    std::string name;
    std::string file;
    bool defined = false;
};

using Decls = std::map<std::string, Decl>;

struct IndexContext {
    Decls* decls;
    asp::FunctionRef<bool(std::string const&)> keep;
};

static CXChildVisitResult index_visitor(CXCursor cursor, CXCursor, CXClientData client_data) {
    auto& context = *static_cast<IndexContext*>(client_data);
    auto const kind = clang_getCursorKind(cursor);
    if (kind == CXCursor_Namespace) return CXChildVisit_Recurse;
    if (!is_type_decl(kind)) return CXChildVisit_Continue;

    auto name = namespace_scoped_name(cursor);
    if (!name) return CXChildVisit_Continue;
    auto file = file_of(cursor);
    if (!context.keep(file)) return CXChildVisit_Continue;

    bool const defined = clang_isCursorDefinition(cursor) != 0;
    auto& existing = (*context.decls)[*name];
    if (existing.name.empty() || (defined && !existing.defined)) existing = Decl{cursor, *name, file, defined};
    return CXChildVisit_Continue;
}

static Decls index_declarations(CXTranslationUnit translation_unit, asp::FunctionRef<bool(std::string const&)> keep) {
    Decls decls;
    IndexContext context{&decls, keep};
    clang_visitChildren(clang_getTranslationUnitCursor(translation_unit), index_visitor, &context);
    return decls;
}

static std::optional<std::pair<std::string, bool>> type_target(CXType type) {
    bool by_value = true;
    for (int depth_guard = 0; depth_guard < 16; ++depth_guard) {
        switch (type.kind) {
            case CXType_Pointer:
            case CXType_LValueReference:
            case CXType_RValueReference:
                by_value = false;
                type = clang_getPointeeType(type);
                continue;
            case CXType_ConstantArray:
            case CXType_IncompleteArray:
            case CXType_VariableArray: type = clang_getArrayElementType(type); continue;
            case CXType_Elaborated: type = clang_Type_getNamedType(type); continue;
            default: break;
        }
        break;
    }
    CXCursor decl = clang_getTypeDeclaration(type);
    if (clang_Cursor_isNull(decl) || !is_type_decl(clang_getCursorKind(decl))) return std::nullopt;
    auto name = namespace_scoped_name(decl);
    if (!name) return std::nullopt;
    return std::pair{*name, by_value};
}

struct Dependency {
    std::string name;
    bool hard;
};

static std::vector<Dependency> dependencies(CXCursor decl) {
    std::vector<Dependency> result;
    auto const add = [&](CXType type, bool soft) {
        if (auto target = type_target(type)) result.push_back({target->first, target->second && !soft});
    };

    auto const kind = clang_getCursorKind(decl);
    if (kind == CXCursor_TypedefDecl || kind == CXCursor_TypeAliasDecl) {
        add(clang_getTypedefDeclUnderlyingType(decl), false);
    } else if (is_record(kind)) {
        visit(decl, [&](CXCursor child) {
            switch (clang_getCursorKind(child)) {
                case CXCursor_CXXBaseSpecifier:
                case CXCursor_FieldDecl: add(clang_getCursorType(child), false); break;
                case CXCursor_VarDecl: add(clang_getCursorType(child), true); break;
                case CXCursor_CXXMethod:
                case CXCursor_Constructor:
                case CXCursor_Destructor:
                    add(clang_getCursorResultType(child), true);
                    for (int argument_index = 0, argument_count = clang_Cursor_getNumArguments(child);
                         argument_index < argument_count; ++argument_index)
                        add(clang_getCursorType(clang_Cursor_getArgument(child, static_cast<unsigned>(argument_index))),
                            true);
                    break;
                default: break;
            }
            return CXChildVisit_Continue;
        });
    }
    return result;
}

static constexpr auto kScaffoldingMarkers = std::to_array<std::string_view>({"geode::", "tulip::", "Geode", "GEODE"});

static bool is_geode_scaffolding(std::string const& text) {
    return asp::iter::from(kScaffoldingMarkers).any([&](std::string_view marker) { return text.contains(marker); });
}

static std::string pretty(CXCursor cursor, CXPrintingPolicy policy) {
    auto text = to_string(clang_getCursorPrettyPrinted(cursor, policy));
    text = cpp::replace_all(std::move(text), "__null", "nullptr");  // what clang makes of NULL
    return trim_end(std::move(text));
}

static std::string print_declaration(Decl const& decl) {
    CXCursor cursor = decl.cursor;
    CXPrintingPolicy policy = clang_getCursorPrintingPolicy(cursor);
    clang_PrintingPolicy_setProperty(policy, CXPrintingPolicy_TerseOutput, 0);
    clang_PrintingPolicy_setProperty(policy, CXPrintingPolicy_IncludeTagDefinition, 1);

    std::string declaration_text;
    auto const kind = clang_getCursorKind(cursor);
    if (!is_record(kind)) {
        declaration_text = pretty(cursor, policy);
        if (!declaration_text.ends_with(';')) declaration_text += ';';
        clang_PrintingPolicy_dispose(policy);
        return declaration_text;
    }

    auto const keyword = kind == CXCursor_ClassDecl ? "class" : kind == CXCursor_StructDecl ? "struct" : "union";
    declaration_text = fmt::format("{} {}", keyword, to_string(clang_getCursorSpelling(cursor)));

    std::vector<std::string> bases;
    visit(cursor, [&](CXCursor base) {
        if (clang_getCursorKind(base) == CXCursor_CXXBaseSpecifier) {
            bases.push_back(
                fmt::format(
                    "{} {}{}", access_name(clang_getCXXAccessSpecifier(base)),
                    clang_isVirtualBase(base) ? "virtual " : "",
                    to_string(clang_getTypeSpelling(clang_getCursorType(base)))));
        }
        return CXChildVisit_Continue;
    });
    if (!bases.empty()) declaration_text += fmt::format(" : {}", fmt::join(bases, ", "));
    declaration_text += " {\n";

    visit(cursor, [&](CXCursor member) {
        switch (clang_getCursorKind(member)) {
            case CXCursor_CXXAccessSpecifier:
                declaration_text += fmt::format("{}:\n", access_name(clang_getCXXAccessSpecifier(member)));
                return CXChildVisit_Continue;
            case CXCursor_CXXBaseSpecifier:
            case CXCursor_FriendDecl:
            case CXCursor_StaticAssert:
            case CXCursor_UnexposedDecl: return CXChildVisit_Continue;
            default: break;
        }
        auto text = pretty(member, policy);
        if (text.empty() || is_geode_scaffolding(text)) return CXChildVisit_Continue;
        if (!text.ends_with(';')) text += ';';
        declaration_text += "    " + cpp::replace_all(text, "\n", "\n    ") + "\n";
        return CXChildVisit_Continue;
    });
    declaration_text += "};";
    clang_PrintingPolicy_dispose(policy);
    return declaration_text;
}

struct Options {
    Path bindings;
    Path sdk;
    Path out;
    Path data = Path{BROMAIDA_DATA_DIR};
    Path stubs = Path{BROMAIDA_SDKGEN_STUBS};
    std::string platform = "android64";
    bool install = false;
    std::vector<Path> include_dirs;
    std::vector<std::string> umbrella{"Geode/cocos/include/cocos2d.h", "Geode/cocos/extensions/cocos-ext.h"};
};

[[noreturn]] static void fail(std::string const& message) {
    std::fprintf(stderr, "bromaida-sdkgen: %s\n", message.c_str());
    std::exit(1);
}

static Options read_options(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) fail(fmt::format("{} needs a value", arg));
            return argv[++i];
        };
        if (arg == "--bindings")
            options.bindings = Path{value()};
        else if (arg == "--sdk")
            options.sdk = Path{value()};
        else if (arg == "--out")
            options.out = Path{value()};
        else if (arg == "--data")
            options.data = Path{value()};
        else if (arg == "--stubs")
            options.stubs = Path{value()};
        else if (arg == "--platform")
            options.platform = value();
        else if (arg == "--install")
            options.install = true;
        else if (arg == "--include-dir")
            options.include_dirs.push_back(Path{value()});
        else if (arg == "--umbrella")
            options.umbrella.push_back(value());
        else
            fail(fmt::format("unknown argument {}", arg));
    }
    if (options.bindings.empty() || options.sdk.empty() || options.out.empty()) {
        fail(
            "usage: bromaida-sdkgen --bindings <folder> --sdk <geode>/loader/include --out <folder> "
            "[--platform android64|android32] [--install] [--include-dir <dir>]...");
    }
    return options;
}

static std::vector<std::string> sdk_arguments(Options const& options, std::string const& resource_dir) {
    std::vector<std::string> clang_args{"-x", "c++", "-std=c++23", "-ferror-limit=0", "-resource-dir=" + resource_dir};
    if (options.platform == "android64") {
        clang_args.insert(clang_args.end(), {"-D__ANDROID__", "-DANDROID", "-D__aarch64__"});
    } else if (options.platform == "android32") {
        clang_args.insert(clang_args.end(), {"-D__ANDROID__", "-DANDROID", "-D__arm__"});
    } else {
        fail(
            fmt::format(
                "platform '{}' is not supported yet: the SDK's Windows, macOS and iOS parts need their own stub system "
                "headers (see tools/sdkgen/stubs). android64 and android32 work.",
                options.platform));
    }
    clang_args.insert(clang_args.end(), {"-include", "cstdint", "-include", "cstring"});
    clang_args.push_back("-isystem" + options.stubs.string());
    clang_args.push_back("-isystem" + (options.stubs / "android").string());
    for (auto const& dir : options.include_dirs)
        clang_args.push_back("-isystem" + dir.string());
    clang_args.push_back("-I" + options.sdk.string());
    clang_args.push_back("-I" + (parent_dir(options.bindings) / "include").string());  // Geode/Enums.hpp
    clang_args.push_back("-I" + (options.sdk / "Geode/cocos/include").string());
    return clang_args;
}

static std::string command_output(std::string const& command) {
    std::string output;
    if (FILE* pipe = popen(command.c_str(), "r")) {
        char buffer[512];
        while (std::fgets(buffer, sizeof buffer, pipe))
            output += buffer;
        pclose(pipe);
    }
    return trim_end(std::move(output));
}

static std::vector<std::string> virtual_signatures(CXCursor record) {
    std::vector<std::string> signatures;
    visit(record, [&](CXCursor method) {
        auto kind = clang_getCursorKind(method);
        if ((kind != CXCursor_CXXMethod && kind != CXCursor_Destructor) || !clang_CXXMethod_isVirtual(method)) {
            return CXChildVisit_Continue;
        }
        auto return_text = to_string(clang_getTypeSpelling(clang_getCanonicalType(clang_getCursorResultType(method))));
        // only primitives compare reliably
        bool const primitive = !return_text.contains("::") && !return_text.contains('<');
        signatures.push_back(
            fmt::format(
                "{} {}({} args)", primitive ? return_text : "?", to_string(clang_getCursorSpelling(method)),
                clang_Cursor_getNumArguments(method)));
        return CXChildVisit_Continue;
    });
    return signatures;
}

int main(int argc, char** argv) {
    auto const options = read_options(argc, argv);
    auto const resource_dir = command_output("clang -print-resource-dir");
    if (resource_dir.empty()) fail("clang -print-resource-dir printed nothing: is clang installed?");

    auto const platform = platform_from_string(options.platform).value_or(Platform::Android64);
    auto const out_dir = options.out;
    if (auto made = asp::fs::createDirAll(out_dir); made.isErr()) fail("cannot create the output folder");

    auto folder_result = load_broma_folder(options.bindings);
    if (folder_result.isErr()) fail(folder_result.unwrapErr());
    auto broma_folder = std::move(folder_result).unwrap();

    auto profiles = load_profiles(options.data / "profiles");
    auto version = GdVersion::guess(options.bindings);
    Profile const* profile = version ? select_profile(profiles.profiles, *version) : nullptr;
    if (!profile) profile = select_profile(profiles.profiles, GdVersion{99, 9999});
    if (!profile) fail("no profiles found in " + (options.data / "profiles").string());
    std::printf("profile %s, platform %s\n", profile->name.c_str(), options.platform.c_str());

    auto bundle = load_bundle(options.data / "sdk" / profile->sdk);
    if (bundle.isErr()) fail(bundle.unwrapErr());

    constexpr std::string_view kSupplementName = "sdk_supplement.hpp";

    std::erase_if(
        bundle.unwrap().manifest.headers, [&](BundleEntry const& entry) { return entry.file == kSupplementName; });
    auto flavor_choice = resolve_flavor(*profile, platform, options.data / "stl");
    if (flavor_choice.flavor.isErr()) fail(flavor_choice.flavor.unwrapErr());
    auto const flavor = std::move(flavor_choice.flavor).unwrap();

    std::vector<broma::Class const*> classes;
    std::vector<std::string> unavailable;
    for (auto const& broma_class : broma_folder.root.classes) {
        if (has_platform(broma_class.attributes.missing, platform)) {
            unavailable.push_back(broma_class.name);
        } else {
            classes.push_back(&broma_class);
        }
    }
    ClassGraph graph{classes, platform};

    auto const generate = [&](Bundle const& bundle_to_use) {
        return generate_types_header(
            CodegenInput{
                .platform = platform,
                .classes = classes,
                .unavailable_classes = unavailable,
                .bundle = bundle_to_use,
                .defines = profile->defines,
                .broma_dir = options.bindings,
                .generator_version = "sdkgen"},
            graph);
    };
    auto baseline = generate(bundle.unwrap());
    auto const baseline_file = out_dir / "baseline.hpp";
    (void)asp::fs::write(baseline_file, baseline.text);

    Index index;
    std::vector<std::string> baseline_args{
        "-x",
        "c++",
        "-std=c++17",
        "-ferror-limit=0",
        "-resource-dir=" + resource_dir,
        "-nostdlibinc",
        "-nostdinc++",
        "-isystem" + flavor.dir.string()};
    auto baseline_parsed = parse(index, baseline_file, baseline_args);
    if (!baseline_parsed.unit.translation_unit) fail("libclang could not parse the baseline header");
    auto const known =
        index_declarations(baseline_parsed.unit.translation_unit, [](std::string const&) { return true; });

    std::set<std::string> wanted;
    for (auto const& name : graph.referenced_types()) {
        if (!known.contains(name)) wanted.insert(name);
    }
    std::printf("%zu types are referenced by the bindings and not declared by the baseline\n", wanted.size());

    std::string umbrella_text;
    for (auto const& header : options.umbrella)
        umbrella_text += fmt::format("#include <{}>\n", header);
    auto const umbrella_file = out_dir / "umbrella.cpp";
    (void)asp::fs::write(umbrella_file, umbrella_text);

    auto sdk_parsed = parse(index, umbrella_file, sdk_arguments(options, resource_dir));
    if (!sdk_parsed.unit.translation_unit) fail("libclang could not parse the SDK");
    std::printf("SDK parsed with %zu errors\n", sdk_parsed.errors.size());
    for (std::size_t i = 0; i < sdk_parsed.errors.size() && i < 5; ++i)
        std::printf("  %s\n", sdk_parsed.errors[i].text.c_str());

    auto const sdk_root = options.sdk.string();
    auto const sdk_root_bindings = (parent_dir(options.bindings) / "include").string();
    auto const sdk = index_declarations(sdk_parsed.unit.translation_unit, [&](std::string const& file) {
        return file.starts_with(sdk_root) || file.starts_with(sdk_root_bindings);
    });

    std::map<std::string, std::set<std::string>> hard;
    std::set<std::string> soft, picked, unresolved;
    std::deque<std::string> queue;
    for (auto const& name : wanted) {
        if (sdk.contains(name)) {
            queue.push_back(name);
        } else {
            unresolved.insert(name);
        }
    }
    while (!queue.empty()) {
        auto const name = queue.front();
        queue.pop_front();
        if (!picked.insert(name).second) continue;

        for (auto const& dep : dependencies(sdk.at(name).cursor)) {
            if (dep.name.starts_with("geode::") || dep.name.starts_with("tulip::")) continue;
            if (dep.name == name || !sdk.contains(dep.name)) continue;
            if (known.contains(dep.name)) {
                if (!dep.hard) soft.insert(dep.name);
                continue;
            }
            if (dep.hard) {
                hard[name].insert(dep.name);
                queue.push_back(dep.name);
            } else {
                soft.insert(dep.name);
            }
        }
    }
    std::vector<std::string> forward;
    for (auto const& name : soft) {
        if (!picked.contains(name)) forward.push_back(name);
    }

    std::vector<std::string> order;
    std::set<std::string> visiting, done;
    auto place = [&](this auto const& self, std::string const& name) -> void {
        if (done.contains(name) || !visiting.insert(name).second) return;
        for (auto const& dep : hard[name])
            self(dep);
        done.insert(name);
        order.push_back(name);
    };
    for (auto const& name : picked)
        place(name);

    std::string text = fmt::format(
        "// Generated by bromaida-sdkgen from {} ({}), do not modify.\n"
        "// Types the bindings refer to that nothing else declares, with what they need.\n\n",
        options.sdk.string(), options.platform);
    auto emit = [&](std::string const& name, std::string const& body) {
        auto qualified_name = cpp::split_qualified(name);
        text += cpp::wrap_namespaces(qualified_name.namespaces, body, false) + "\n";
    };
    for (auto const& name : forward) {
        auto const& decl = sdk.at(name);
        auto const keyword = is_record(clang_getCursorKind(decl.cursor)) ? "class" : nullptr;
        if (keyword) emit(name, fmt::format("class {};", cpp::split_qualified(name).bare));
    }
    if (!forward.empty()) text += "\n";
    for (auto const& name : order)
        emit(name, print_declaration(sdk.at(name)));

    auto const supplement_file = out_dir / "sdk_supplement.hpp";
    if (auto written = asp::fs::write(supplement_file, text); written.isErr()) fail("cannot write the supplement");

    if (options.install) {
        auto target = options.data / "sdk" / profile->sdk / kSupplementName;
        if (auto written = asp::fs::write(target, text); written.isErr()) fail("cannot write " + target.string());
        std::printf("installed into %s\n", target.string().c_str());
    }

    std::printf("\n%zu declarations written to %s\n", order.size(), supplement_file.string().c_str());
    for (auto const& name : order)
        std::printf("  + %s\n", name.c_str());
    for (auto const& name : forward)
        std::printf("  . %s (forward declaration)\n", name.c_str());
    for (auto const& name : unresolved)
        std::printf("  ! %s is referenced but is in neither the bundle nor the SDK\n", name.c_str());

    std::map<std::string, CXCursor> defined_in_baseline;
    for (auto const& [name, decl] : known) {
        if (decl.defined && is_record(clang_getCursorKind(decl.cursor))) defined_in_baseline.emplace(name, decl.cursor);
    }
    std::size_t stale = 0;
    for (auto const& [name, cursor] : defined_in_baseline) {
        auto sdk_match = sdk.find(name);
        if (sdk_match == sdk.end() || !sdk_match->second.defined) continue;
        if (graph.find(name)) continue;
        auto bundle_virtuals = virtual_signatures(cursor);
        auto sdk_virtuals = virtual_signatures(sdk_match->second.cursor);
        if (bundle_virtuals.empty() && sdk_virtuals.empty()) continue;
        if (bundle_virtuals != sdk_virtuals) {
            ++stale;
            std::printf("\nstale: %s differs from the SDK\n", name.c_str());
            for (std::size_t i = 0; i < std::max(bundle_virtuals.size(), sdk_virtuals.size()); ++i) {
                auto const left = i < bundle_virtuals.size() ? bundle_virtuals[i] : "(none)";
                auto const right = i < sdk_virtuals.size() ? sdk_virtuals[i] : "(none)";
                if (left != right)
                    std::printf("  virtual #%zu: bundle `%s`, SDK `%s`\n", i, left.c_str(), right.c_str());
            }
        }
    }
    if (stale == 0) std::printf("\nno stale class definitions found\n");

    auto const check_dir = out_dir / "bundle";
    (void)asp::fs::removeDirAll(check_dir, false);
    if (auto copied = asp::fs::copy(bundle.unwrap().dir, check_dir); copied.isErr()) fail("cannot copy the bundle");
    (void)asp::fs::write(check_dir / "sdk_supplement.hpp", text);

    auto with_supplement = bundle.unwrap();
    with_supplement.dir = check_dir;
    BundleEntry supplement;
    supplement.file = std::string{kSupplementName};
    supplement.optional = true;
    auto& entries = with_supplement.manifest.headers;
    auto after = std::ranges::find_if(entries, [](BundleEntry const& entry) { return entry.file == "cocos2d.hpp"; });
    entries.insert(after == entries.end() ? entries.end() : after + 1, supplement);

    auto validated = generate(with_supplement);
    auto const validate_file = out_dir / "validate.hpp";
    (void)asp::fs::write(validate_file, validated.text);

    auto validated_parsed = parse(index, validate_file, baseline_args);
    if (!validated_parsed.unit.translation_unit) fail("libclang could not parse the validated header");

    unsigned section_start = 0;
    for (auto const [i, line] : asp::iter::enumerate(cpp::split_lines(validated.text))) {
        if (line.starts_with("// Broma class forward-declarations")) {
            section_start = static_cast<unsigned>(i) + 1;
            break;
        }
    }
    std::size_t section_errors = 0;
    for (auto const& entry : validated_parsed.errors) {
        if (entry.file.ends_with("validate.hpp") && entry.line >= section_start) {
            ++section_errors;
            std::printf("  error at line %u: %s\n", entry.line, entry.text.c_str());
        }
    }

    std::vector<std::string> invalid;
    visit(clang_getTranslationUnitCursor(validated_parsed.unit.translation_unit), [&](CXCursor child) {
        if (is_record(clang_getCursorKind(child)) && clang_isCursorDefinition(child) &&
            clang_isInvalidDeclaration(child)) {
            invalid.push_back(to_string(clang_getCursorSpelling(child)));
        }
        return CXChildVisit_Recurse;
    });

    std::printf(
        "\nvalidation: %zu errors in the generated section (%zu in the whole header), %zu invalid classes\n",
        section_errors, validated_parsed.errors.size(), invalid.size());
    for (auto const& name : invalid)
        std::printf("  invalid: %s\n", name.c_str());
    return section_errors == 0 && invalid.empty() ? 0 : 2;
}
