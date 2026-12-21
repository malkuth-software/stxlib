// managed_safepoints_check: runs the profile's passes (pass.hpp) over one
// IR test (tests/*.ll) and checks the printed module against the test's
// directives. The harness's LLVM ships no FileCheck or lit, so this reads a
// small subset of FileCheck's directives from the test file itself:
//
//   ; OPTIONS: <options>        the passes' -managed-safepoints-* options
//   ; PIPELINE: <pipeline>      run this -passes= pipeline (default<O2>,
//                               thinlto-pre-link<O2>, thinlto<O2>,
//                               lto-pre-link<O2>, lto<O2>) with the passes
//                               registered at their extension points, as the
//                               plugin registers them; without it, the two
//                               passes run alone
//   ; CHECK-LABEL: <text>       a later line holds <text>; the search for
//   ; CHECK: <text>             the next directive starts after it
//   ; CHECK-NEXT: <text>        the line right after the last match holds it
//   ; CHECK-NOT: <text>         no line between the matches around it holds it
//   ; EXPECT-ERROR: <text>      the passes report an error holding <text>
//
// Texts are literal substrings of one printed line (no patterns, no
// variables). Exit status: 0 the test passed, 1 it failed, 2 it could not
// run.

#include "pass.hpp"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DiagnosticHandler.h"
#include "llvm/IR/DiagnosticInfo.h"
#include "llvm/IR/DiagnosticPrinter.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

enum class Kind { label, check, next, absent, error };

struct Directive {
    Kind kind;
    std::string text;
    std::size_t line;
};

// The passes' errors (DiagnosticInfoUnsupported), kept for EXPECT-ERROR.
class Collector final : public llvm::DiagnosticHandler {
public:
    explicit Collector(std::vector<std::string>& errors) : errors_(errors) {}

    bool handleDiagnostics(const llvm::DiagnosticInfo& information) override {
        if (information.getSeverity() == llvm::DS_Error) {
            std::string text;
            llvm::raw_string_ostream stream(text);
            llvm::DiagnosticPrinterRawOStream printer(stream);
            information.print(printer);
            errors_.push_back(stream.str());
        }
        return true;
    }

private:
    std::vector<std::string>& errors_;
};

[[nodiscard]] bool directive_of(llvm::StringRef line, const std::size_t number, Directive& directive,
                                std::vector<std::string>& options, std::string& pipeline) {
    llvm::StringRef text = line.trim();
    if (!text.consume_front(";")) {
        return false;
    }
    text = text.ltrim();
    if (text.consume_front("OPTIONS:")) {
        llvm::SmallVector<llvm::StringRef, 4> parts;
        text.split(parts, ' ', -1, false);
        for (const llvm::StringRef part : parts) {
            options.push_back(part.str());
        }
        return false;
    }
    if (text.consume_front("PIPELINE:")) {
        pipeline = text.trim().str();
        return false;
    }
    Kind kind = Kind::check;
    if (text.consume_front("CHECK-LABEL:")) {
        kind = Kind::label;
    } else if (text.consume_front("CHECK-NEXT:")) {
        kind = Kind::next;
    } else if (text.consume_front("CHECK-NOT:")) {
        kind = Kind::absent;
    } else if (text.consume_front("CHECK:")) {
        kind = Kind::check;
    } else if (text.consume_front("EXPECT-ERROR:")) {
        kind = Kind::error;
    } else {
        return false;
    }
    directive.kind = kind;
    directive.text = text.trim().str();
    directive.line = number;
    return true;
}

[[nodiscard]] bool none_between(const std::vector<std::string>& lines, const std::size_t from, const std::size_t to,
                                const std::vector<const Directive*>& absent, const std::string& path) {
    for (const Directive* directive : absent) {
        for (std::size_t index = from; index < to && index < lines.size(); ++index) {
            if (llvm::StringRef(lines[index]).contains((*directive).text)) {
                llvm::errs() << path << ":" << (*directive).line << ": CHECK-NOT: found \"" << (*directive).text
                             << "\" in: " << lines[index] << "\n";
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] int check_output(const std::vector<Directive>& directives, const std::vector<std::string>& lines,
                               const std::string& path) {
    std::size_t cursor = 0U;
    std::vector<const Directive*> absent;
    for (const Directive& directive : directives) {
        if (directive.kind == Kind::error) {
            continue;
        }
        if (directive.kind == Kind::absent) {
            absent.push_back(&directive);
            continue;
        }
        if (directive.kind == Kind::next) {
            if (cursor >= lines.size() || !llvm::StringRef(lines[cursor]).contains(directive.text)) {
                llvm::errs() << path << ":" << directive.line << ": CHECK-NEXT: \"" << directive.text
                             << "\" is not on the next line\n";
                return 1;
            }
            if (!none_between(lines, cursor, cursor, absent, path)) {
                return 1;
            }
            absent.clear();
            cursor = cursor + 1U;
            continue;
        }
        std::size_t found = cursor;
        while (found < lines.size() && !llvm::StringRef(lines[found]).contains(directive.text)) {
            found = found + 1U;
        }
        if (found >= lines.size()) {
            llvm::errs() << path << ":" << directive.line << ": CHECK: \"" << directive.text
                         << "\" not found after line " << cursor << " of the output\n";
            return 1;
        }
        if (!none_between(lines, cursor, found, absent, path)) {
            return 1;
        }
        absent.clear();
        cursor = found + 1U;
    }
    if (!none_between(lines, cursor, lines.size(), absent, path)) {
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        llvm::errs() << "usage: managed_safepoints_check TEST.ll\n";
        return 2;
    }
    const std::string path = argv[1];
    llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> file = llvm::MemoryBuffer::getFile(path);
    if (!file) {
        llvm::errs() << "managed_safepoints_check: cannot read " << path << "\n";
        return 2;
    }
    std::vector<Directive> directives;
    std::vector<std::string> options;
    std::string pipeline;
    llvm::SmallVector<llvm::StringRef, 64> source_lines;
    (*(*file)).getBuffer().split(source_lines, '\n', -1, true);
    for (std::size_t index = 0U; index < source_lines.size(); ++index) {
        Directive directive{Kind::check, "", 0U};
        if (directive_of(source_lines[index], index + 1U, directive, options, pipeline)) {
            directives.push_back(directive);
        }
    }
    std::vector<const char*> arguments;
    arguments.push_back(argv[0]);
    for (const std::string& option : options) {
        arguments.push_back(option.c_str());
    }
    if (!llvm::cl::ParseCommandLineOptions(static_cast<int>(arguments.size()), arguments.data(),
                                           "managed_safepoints_check", &llvm::errs())) {
        return 2;
    }

    llvm::LLVMContext context;
    std::vector<std::string> errors;
    context.setDiagnosticHandler(std::make_unique<Collector>(errors));
    llvm::SMDiagnostic problem;
    std::unique_ptr<llvm::Module> module = llvm::parseIRFile(path, problem, context);
    if (module == nullptr) {
        problem.print("managed_safepoints_check", llvm::errs());
        return 2;
    }

    llvm::LoopAnalysisManager loop_analyses;
    llvm::FunctionAnalysisManager function_analyses;
    llvm::CGSCCAnalysisManager cgscc_analyses;
    llvm::ModuleAnalysisManager module_analyses;
    llvm::PassBuilder builder;
    builder.registerModuleAnalyses(module_analyses);
    builder.registerCGSCCAnalyses(cgscc_analyses);
    builder.registerFunctionAnalyses(function_analyses);
    builder.registerLoopAnalyses(loop_analyses);
    builder.crossRegisterProxies(loop_analyses, function_analyses, cgscc_analyses, module_analyses);
    llvm::ModulePassManager passes;
    if (pipeline.empty()) {
        passes.addPass(stxlib_managed::BoundariesPass());
        passes.addPass(stxlib_managed::SafepointsPass());
    } else {
        stxlib_managed::register_passes(builder, stxlib_managed::Form::plugin);
        llvm::Error parsed = builder.parsePassPipeline(passes, pipeline);
        if (parsed) {
            llvm::errs() << path << ": PIPELINE: " << llvm::toString(std::move(parsed)) << "\n";
            return 2;
        }
    }
    passes.run(*module, module_analyses);

    bool expects_error = false;
    for (const Directive& directive : directives) {
        if (directive.kind != Kind::error) {
            continue;
        }
        expects_error = true;
        bool seen = false;
        for (const std::string& error : errors) {
            seen = seen || llvm::StringRef(error).contains(directive.text);
        }
        if (!seen) {
            llvm::errs() << path << ":" << directive.line << ": EXPECT-ERROR: \"" << directive.text
                         << "\" was not reported\n";
            return 1;
        }
    }
    if (!expects_error && !errors.empty()) {
        llvm::errs() << path << ": the passes reported: " << errors.front() << "\n";
        return 1;
    }
    if (llvm::verifyModule(*module, &llvm::errs())) {
        llvm::errs() << path << ": the instrumented module does not verify\n";
        return 1;
    }
    std::string printed;
    llvm::raw_string_ostream stream(printed);
    (*module).print(stream, nullptr);
    llvm::SmallVector<llvm::StringRef, 256> printed_lines;
    llvm::StringRef(stream.str()).split(printed_lines, '\n', -1, true);
    std::vector<std::string> lines;
    for (const llvm::StringRef line : printed_lines) {
        lines.push_back(line.str());
    }
    const int status = check_output(directives, lines, path);
    if (status != 0) {
        llvm::errs() << "---- the instrumented module ----\n" << stream.str();
    }
    return status;
}
