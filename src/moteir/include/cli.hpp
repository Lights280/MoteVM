#pragma once
#include <ostream>
#include <string>

namespace CLI
{
    struct Options
    {
        bool help = false;
        bool version = false;
        bool outputSet = false;
        std::string output;
        std::string entry = "main";
        std::string moduleName;
        std::string writableGlobals = "const";
        bool hostManifestSet = false;
        std::string hostManifest;
        std::string input;
    };

    int parse(int argc, char *argv[], Options &options, std::string &error);
    void printUsage(std::ostream &out);
    void printVersion(std::ostream &out);
    int run(const Options &options, std::ostream &out, std::ostream &err);
}
