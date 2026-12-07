#pragma once
// Offline static linker for MOTEBC 1.0 modules.
//
// Each input is a complete .mbc image. IMPORTS entries that match an exported
// function (FUNCS bit0) in another input are rewritten from HOSTCALL to CALL;
// the result is one ordinary module. Nothing here runs at module load time.

#include <span>
#include <string>
#include <vector>

#include "common/diagnostics.hpp"
#include "common/types.hpp"

namespace LINK
{
    struct Input
    {
        std::string name;            // diagnostics only
        std::span<const byte> bytes; // a complete MOTEBC image
    };

    struct Options
    {
        bool noDebug = false;
        bool allowConstShift = false;        // see link.cpp: const_addr/const_len guard
        std::string entryName;               // empty: first input's header entry
        std::string moduleName;              // empty: first input's META key 1
        std::vector<std::string> hostImports; // names that must stay host imports
    };

    // Merges the inputs in order and writes a standard MOTEBC 1.0 image.
    // Returns false and reports diagnostics on any error.
    bool link(std::span<const Input> inputs, const Options &options,
              TOOL::Diagnostics &diagnostics, std::vector<byte> &outImage);
}
