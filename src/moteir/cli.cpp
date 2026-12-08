#include "cli.hpp"

#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "asm/assembler.hpp"
#include "common/cli.hpp"
#include "common/diagnostics.hpp"
#include "common/io.hpp"
#include "common/path.hpp"
#include "define.hpp"
#include "ir/ir.hpp"

namespace
{
    std::string defaultOutput(const std::string &input)
    {
        if (input == "-")
            return std::string();
        const std::size_t slash = input.find_last_of("/\\");
        const std::size_t dot = input.find_last_of('.');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
            return input.substr(0, dot) + ".mta";
        return input + ".mta";
    }

    std::string moduleNameFromInput(const std::string &input)
    {
        if (input == "-")
            return std::string();
        const std::size_t slash = input.find_last_of("/\\");
        std::string name = slash == std::string::npos ? input : input.substr(slash + 1);
        const std::size_t dot = name.find_last_of('.');
        if (dot != std::string::npos)
            name = name.substr(0, dot);
        return name;
    }

    bool internalDiagnostic(const TOOL::Diagnostics &diagnostics)
    {
        for (const TOOL::Diagnostic &item : diagnostics.items())
            if (item.code == "E058" || item.code == "E059")
                return true;
        return false;
    }
}

int CLI::parse(int argc, char *argv[], Options &options, std::string &error)
{
    TOOL::ArgReader args(argc, argv, "hvo", "o");
    bool endOfOptions = false;
    std::string argument;
    while (args.next(argument))
    {
        if (!endOfOptions && TOOL::isEndOfOptions(argument))
        {
            endOfOptions = true;
            args.disableExpansion();
            continue;
        }
        if (!endOfOptions && (argument == "-h" || argument == "--help"))
        {
            options.help = true;
            return 0;
        }
        if (!endOfOptions && (argument == "-v" || argument == "--version"))
        {
            options.version = true;
            return 0;
        }
        if (!endOfOptions && (argument == "-o" || TOOL::matchesOption(argument, "--output")))
        {
            const std::string_view name = argument == "-o" ? "-o" : "--output";
            if (!TOOL::optionValue(argument, name, args, options.output))
            {
                error = "option '" + std::string(name) +
                        "' needs a value (use '" + std::string(name) + " FILE')";
                return 1;
            }
            options.outputSet = true;
            continue;
        }
        if (!endOfOptions && TOOL::matchesOption(argument, "--entry"))
        {
            if (!TOOL::optionValue(argument, "--entry", args, options.entry))
            {
                error = "option '--entry' needs a value (use '--entry NAME')";
                return 1;
            }
            continue;
        }
        if (!endOfOptions && TOOL::matchesOption(argument, "--module-name"))
        {
            if (!TOOL::optionValue(argument, "--module-name", args, options.moduleName))
            {
                error = "option '--module-name' needs a value (use '--module-name NAME')";
                return 1;
            }
            continue;
        }
        if (!endOfOptions && TOOL::matchesOption(argument, "--host-manifest"))
        {
            if (!TOOL::optionValue(argument, "--host-manifest", args,
                                   options.hostManifest))
            {
                error = "option '--host-manifest' needs a value "
                        "(use '--host-manifest FILE')";
                return 1;
            }
            options.hostManifestSet = true;
            continue;
        }
        if (!endOfOptions && TOOL::matchesOption(argument, "--writable-globals"))
        {
            if (!TOOL::optionValue(argument, "--writable-globals", args,
                                   options.writableGlobals))
            {
                error = "option '--writable-globals' needs a value "
                        "(use '--writable-globals=const|runtime')";
                return 1;
            }
            if (options.writableGlobals != "const" &&
                options.writableGlobals != "runtime")
            {
                error = "option '--writable-globals' must be 'const' or 'runtime'";
                return 1;
            }
            continue;
        }
        if (!endOfOptions && TOOL::isOptionToken(argument))
        {
            error = "unknown option '" + argument + "'" +
                    TOOL::optionSuggestion(
                        argument, {"-h", "--help", "-v", "--version", "-o", "--output",
                                   "--entry", "--module-name", "--writable-globals",
                                   "--host-manifest"});
            return 1;
        }
        if (!options.input.empty())
        {
            error = "only one input file is supported";
            return 1;
        }
        options.input = argument;
    }

    if (options.help || options.version)
        return 0;
    if (options.input.empty())
    {
        error = "missing input file (usage: moteir [options] <input.ll>)";
        return 1;
    }
    if (options.input == "-" && !options.outputSet)
    {
        error = "stdin input requires an explicit -o/--output";
        return 1;
    }
    if (options.outputSet && options.output == "-")
    {
        // stdout is allowed
    }
    else if (options.outputSet && !TOOL::isStdioToken(options.input) &&
             TOOL::samePath(options.input, options.output))
    {
        error = "output is also the input file '" + options.input + "'";
        return 1;
    }
    if (options.hostManifestSet && !TOOL::isStdioToken(options.input) &&
        TOOL::samePath(options.input, options.hostManifest))
    {
        error = "host manifest is also the input file '" + options.input + "'";
        return 1;
    }
    if (options.hostManifestSet && options.outputSet && options.output != "-" &&
        TOOL::samePath(options.output, options.hostManifest))
    {
        error = "host manifest is also the output file '" + options.output + "'";
        return 1;
    }
    return 0;
}

void CLI::printVersion(std::ostream &out)
{
    TOOL::printVersionLine(out, "moteir", "MOTEBC", MOTEBC_VERSION);
}

void CLI::printUsage(std::ostream &out)
{
    TOOL::printUsageHeader(out, "moteir", "MOTEBC", MOTEBC_VERSION);
    out << "  moteir [options] <input.ll>\n\n";
    out << "options:\n";
    out << "  -o, --output FILE       output .mta (default: input with .mta; '-' = stdout)\n";
    out << "      --entry NAME        entry function (default: main)\n";
    out << "      --module-name NAME  META module name (default: input file stem)\n";
    out << "      --writable-globals=const|runtime\n";
    out << "                          writable global storage (default: const)\n";
    out << "      --host-manifest FILE\n";
    out << "                          write required host imports as name<TAB>arity\n";
    out << "      --version | --help\n\n";
    out << "exit codes:\n";
    out << "  0 success   1 usage   2 input/translation error   4 internal or I/O error\n";
}

int CLI::run(const Options &options, std::ostream &out, std::ostream &err)
{
    if (!TOOL::setBinaryStdio())
    {
        err << "moteir: error: cannot switch stdio to binary mode\n";
        return TOOL::INTERNAL;
    }
    (void)out;

    const std::string display = options.input == "-" ? "<stdin>" : options.input;
    std::vector<byte> source;
    std::string error;
    const bool read =
        options.input == "-"
            ? TOOL::readStdin(source, error, IR::MAX_SOURCE_BYTES)
            : TOOL::readFile(options.input, source, error, IR::MAX_SOURCE_BYTES);
    if (!read)
    {
        err << "moteir: " << display << ": error: " << error << "\n";
        return TOOL::INPUT;
    }

    TOOL::Diagnostics diagnostics;
    IR::Module module;
    const bool parsed = IR::parse(std::span<const byte>(source.data(), source.size()),
                                  module, diagnostics);

    std::string assembly;
    IR::Options irOptions;
    irOptions.entry = options.entry;
    irOptions.moduleName = options.moduleName.empty() ? moduleNameFromInput(options.input)
                                                      : options.moduleName;
    irOptions.writableGlobals = options.writableGlobals == "runtime"
                                    ? IR::WritableGlobals::Runtime
                                    : IR::WritableGlobals::Const;
    std::vector<IR::ImportRequirement> imports;
    const bool lowered =
        parsed && IR::lower(module, irOptions, assembly, diagnostics, &imports);

    diagnostics.sortAndDedup();
    if (!diagnostics.empty())
        err << diagnostics.render("moteir", display);
    if (!parsed || !lowered || diagnostics.failed())
        return internalDiagnostic(diagnostics) ? TOOL::INTERNAL : TOOL::INPUT;

    // Validate the generated text with the same assembler motevm will use.
    TOOL::Diagnostics check;
    ASM::Options assemblyOptions;
    const std::span<const byte> text(reinterpret_cast<const byte *>(assembly.data()),
                                     assembly.size());
    const ASM::AssembleResult result = ASM::assemble(text, assemblyOptions, check);
    check.sortAndDedup();
    if (result.branchRangeExceeded)
    {
        err << "moteir: error: E055: function exceeds the JZ/JNZ branch range\n";
        return TOOL::INPUT;
    }
    if (result.jumpRangeExceeded)
    {
        err << "moteir: error: E060: function exceeds the JMP range\n";
        return TOOL::INPUT;
    }
    if (result.status != TOOL::OK || check.failed())
    {
        if (!check.empty())
            err << check.render("moteir", "<generated>");
        err << "moteir: error: E058: generated Mote Assembly failed verification\n";
        return TOOL::INTERNAL;
    }

    const std::string outputPath =
        options.outputSet ? options.output : defaultOutput(options.input);
    if (outputPath == "-")
    {
        if (!TOOL::writeStdout(text, error))
        {
            err << "moteir: error: " << error << "\n";
            return TOOL::INTERNAL;
        }
    }
    else if (!TOOL::writeFileAtomic(outputPath, text, error))
    {
        err << "moteir: error: " << error << "\n";
        return TOOL::INTERNAL;
    }

    if (options.hostManifestSet)
    {
        std::string manifest;
        for (const IR::ImportRequirement &requirement : imports)
        {
            manifest += requirement.name;
            manifest += '\t';
            manifest += std::to_string(requirement.arity);
            manifest += '\n';
        }
        const std::span<const byte> manifestText(
            reinterpret_cast<const byte *>(manifest.data()), manifest.size());
        if (!TOOL::writeFileAtomic(options.hostManifest, manifestText, error))
        {
            err << "moteir: error: " << error << "\n";
            return TOOL::INTERNAL;
        }
    }
    return TOOL::OK;
}
