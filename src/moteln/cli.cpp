#include "cli.hpp"

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/cli.hpp"
#include "common/diagnostics.hpp"
#include "common/io.hpp"
#include "common/path.hpp"
#include "define.hpp"
#include "link/link.hpp"
#include "parse.hpp"

namespace
{
    // Each input is held twice (raw bytes + Parse copy) and the output is built
    // in memory; 256 MiB is four times the per-module limit.
    constexpr qword MAX_TOTAL_INPUT_BYTES = 256ull << 20;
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
        if (!endOfOptions && argument == "--no-debug")
        {
            options.noDebug = true;
            continue;
        }
        if (!endOfOptions && argument == "--allow-const-shift")
        {
            options.allowConstShift = true;
            continue;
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
            if (!TOOL::optionValue(argument, "--entry", args, options.entryName))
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
        if (!endOfOptions && TOOL::matchesOption(argument, "--host"))
        {
            std::string name;
            if (!TOOL::optionValue(argument, "--host", args, name))
            {
                error = "option '--host' needs a value (use '--host NAME')";
                return 1;
            }
            options.hostImports.push_back(std::move(name));
            continue;
        }
        if (!endOfOptions && TOOL::isOptionToken(argument))
        {
            error = "unknown option '" + argument + "'" +
                    TOOL::optionSuggestion(argument,
                                           {"-h", "--help", "-v", "--version", "-o",
                                            "--output", "--entry", "--module-name",
                                            "--host", "--no-debug", "--allow-const-shift"});
            return 1;
        }
        if (TOOL::isStdioToken(argument))
        {
            error = "stdin input is not supported (link needs input files)";
            return 1;
        }
        options.inputs.push_back(argument);
    }

    if (options.help || options.version)
        return 0;
    if (options.inputs.empty())
    {
        error = "missing input modules (usage: moteln [options] <input.mbc>...)";
        return 1;
    }
    if (!options.outputSet)
    {
        error = "missing -o/--output FILE";
        return 1;
    }
    if (!TOOL::isStdioToken(options.output))
    {
        for (const std::string &input : options.inputs)
            if (TOOL::samePath(input, options.output))
            {
                error = "output is also an input file '" + input + "'";
                return 1;
            }
    }
    return 0;
}

void CLI::printVersion(std::ostream &out)
{
    TOOL::printVersionLine(out, "moteln", "MOTEBC", MOTEBC_VERSION);
}

void CLI::printUsage(std::ostream &out)
{
    TOOL::printUsageHeader(out, "moteln", "MOTEBC", MOTEBC_VERSION);
    out << "  moteln [options] <input.mbc>...\n\n";
    out << "options:\n";
    out << "  -o, --output FILE       linked module (required; '-' = stdout)\n";
    out << "      --entry NAME        entry function (default: first input's entry)\n";
    out << "      --module-name NAME  META module name (default: first input's)\n";
    out << "      --no-debug          omit the DEBUG section\n";
    out << "      --host NAME         keep NAME as a host import (repeatable)\n";
    out << "      --allow-const-shift accept const_addr/const_len index changes\n";
    out << "      --version | --help\n\n";
    out << "exit codes:\n";
    out << "  0 success   1 usage   2 input or link error   4 internal or I/O error\n";
}

int CLI::run(const Options &options, std::ostream &out, std::ostream &err)
{
    if (!TOOL::setBinaryStdio())
    {
        err << "moteln: error: cannot switch stdio to binary mode\n";
        return TOOL::INTERNAL;
    }
    (void)out;

    std::vector<TOOL::Bytes> images(options.inputs.size());
    std::string error;
    qword totalBytes = 0;
    for (std::size_t i = 0; i < options.inputs.size(); ++i)
    {
        if (!TOOL::readFile(options.inputs[i], images[i], error,
                            PARSE::MAX_MODULE_BYTES))
        {
            err << "moteln: " << options.inputs[i] << ": error: " << error << "\n";
            return TOOL::INPUT;
        }
        totalBytes += static_cast<qword>(images[i].size());
        if (totalBytes > MAX_TOTAL_INPUT_BYTES)
        {
            err << "moteln: error: input modules exceed 256 MiB in total\n";
            return TOOL::INPUT;
        }
    }

    // Build the spans only after every buffer is in place.
    std::vector<LINK::Input> inputs;
    inputs.reserve(images.size());
    for (std::size_t i = 0; i < images.size(); ++i)
        inputs.push_back({options.inputs[i],
                          std::span<const byte>(images[i].data(), images[i].size())});

    TOOL::Diagnostics diagnostics;
    LINK::Options link;
    link.noDebug = options.noDebug;
    link.allowConstShift = options.allowConstShift;
    link.entryName = options.entryName;
    link.moduleName = options.moduleName;
    link.hostImports = options.hostImports;

    std::vector<byte> image;
    const bool linked = LINK::link(inputs, link, diagnostics, image);
    diagnostics.sortAndDedup();
    if (!diagnostics.empty())
        err << diagnostics.render("moteln", "");

    // E031/E046/E047 mean an internal invariant or the post-emit self-check
    // failed, not that an input module was invalid (docs/05-toolchain.md §2.4).
    bool internalFailure = false;
    for (const TOOL::Diagnostic &item : diagnostics.items())
        if (item.code == "E031" || item.code == "E046" || item.code == "E047")
            internalFailure = true;
    if (!linked || diagnostics.failed())
        return internalFailure ? TOOL::INTERNAL : TOOL::INPUT;

    if (options.output == "-")
    {
        if (!TOOL::writeStdout(image, error))
        {
            err << "moteln: error: " << error << "\n";
            return TOOL::INTERNAL;
        }
    }
    else if (!TOOL::writeFileAtomic(options.output, image, error))
    {
        err << "moteln: error: " << error << "\n";
        return TOOL::INTERNAL;
    }
    return TOOL::OK;
}
