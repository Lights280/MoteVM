#pragma once
#include <ostream>
#include <string>
#include <vector>

namespace CLI
{
    struct Options
    {
        bool help = false;
        bool version = false;
        bool noDebug = false;
        bool allowConstShift = false;
        bool outputSet = false;
        std::string output;
        std::string entryName;
        std::string moduleName;
        std::vector<std::string> hostImports;
        std::vector<std::string> inputs;
    };

    int parse(int argc, char *argv[], Options &options, std::string &error);
    void printUsage(std::ostream &out);
    void printVersion(std::ostream &out);
    int run(const Options &options, std::ostream &out, std::ostream &err);
}
