#include "link/link.hpp"

#include <cstddef>
#include <map>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "asm/assembly.hpp"
#include "asm/emitter.hpp"
#include "define.hpp"
#include "parse.hpp"

namespace
{
    dword readWord(std::span<const byte> bytes, std::size_t index)
    {
        const std::size_t at = index * ISA::INSTRUCTION_SIZE;
        return static_cast<dword>(bytes[at]) |
               (static_cast<dword>(bytes[at + 1]) << 8) |
               (static_cast<dword>(bytes[at + 2]) << 16) |
               (static_cast<dword>(bytes[at + 3]) << 24);
    }

    // Exact (kind, payload) identity: a std::string key sorts deterministically
    // and holds embedded NULs, unlike a bare std::string_view table.
    std::string constantKey(byte kind, std::span<const byte> payload)
    {
        std::string key;
        key.reserve(payload.size() + 1);
        key.push_back(static_cast<char>(kind));
        if (!payload.empty())
            key.append(reinterpret_cast<const char *>(payload.data()), payload.size());
        return key;
    }

    bool stringConstant(const Parse &module, dword index, std::string &out)
    {
        const PARSE::Image &image = module.image();
        if (index >= image.constants.size())
            return false;
        const PARSE::Constant &constant = image.constants[index];
        if (constant.kind != PARSE::ConstKind::string)
            return false;
        out.assign(reinterpret_cast<const char *>(constant.payload.data()),
                   constant.payload.size());
        return true;
    }

    ASM::NameRef rawName(dword index)
    {
        ASM::NameRef name;
        name.kind = ASM::NameRef::Kind::Raw;
        name.index = index;
        return name;
    }

    std::string inputLabel(std::span<const LINK::Input> inputs, std::size_t index)
    {
        if (index < inputs.size() && !inputs[index].name.empty())
            return "'" + inputs[index].name + "'";
        return "input #" + std::to_string(index + 1);
    }
}

bool LINK::link(std::span<const Input> inputs, const Options &options,
                TOOL::Diagnostics &diagnostics, std::vector<byte> &outImage)
{
    outImage.clear();
    if (inputs.empty())
    {
        diagnostics.error("E040", {}, "no input modules");
        return false;
    }

    std::vector<Parse> modules;
    modules.reserve(inputs.size());
    for (std::size_t i = 0; i < inputs.size(); ++i)
    {
        Parse module;
        int status = module.load(inputs[i].bytes);
        if (status == PARSE::OK)
            status = module.parse();
        if (status != PARSE::OK)
        {
            diagnostics.error("E040", {},
                              inputLabel(inputs, i) + ": " + PARSE::errorText(status));
            return false;
        }
        modules.push_back(std::move(module));
    }

    // --- FUNCS bases ---------------------------------------------------------
    std::vector<dword> funcBase(modules.size(), 0);
    dword totalFunctions = 0;
    for (std::size_t i = 0; i < modules.size(); ++i)
    {
        const dword count = static_cast<dword>(modules[i].functions().size());
        if (totalFunctions > PARSE::MAX_STATIC_COUNT - count)
        {
            diagnostics.error("E045", {}, "merged FUNCS table exceeds 65536 entries");
            return false;
        }
        funcBase[i] = totalFunctions;
        totalFunctions += count;
    }

    // --- exported functions --------------------------------------------------
    struct Export
    {
        std::size_t module = 0;
        dword local = 0;
        dword global = 0;
        dword arity = 0;
    };
    std::map<std::string, Export> exports;
    for (std::size_t i = 0; i < modules.size(); ++i)
    {
        const PARSE::Image &image = modules[i].image();
        for (dword local = 0; local < image.functions.size(); ++local)
        {
            const PARSE::Function &function = image.functions[local];
            if ((function.flags & PARSE::FUNC_FLAG_EXPORTED) == 0)
                continue;
            if (function.name == NO_INDEX) // anonymous: cannot be referenced
                continue;
            std::string name;
            if (!stringConstant(modules[i], function.name, name))
            {
                diagnostics.error("E047", {}, "function name is not a string constant");
                return false;
            }
            const auto [found, inserted] = exports.emplace(
                name, Export{i, local, funcBase[i] + local, function.arity});
            if (!inserted)
                diagnostics.error("E041", {},
                                  "duplicate exported function '" + name + "' in " +
                                      inputLabel(inputs, found->second.module) + " and " +
                                      inputLabel(inputs, i));
        }
    }
    if (diagnostics.failed())
        return false;

    // --- CONST pool ----------------------------------------------------------
    ASM::Module out;
    std::map<std::string, dword> constantIndex;
    std::vector<std::vector<dword>> constMap(modules.size());
    // A module whose local indices survive the merge unchanged (constMap[i][j] == j)
    // keeps both its indices and its constant-pool layout, so const_addr/const_len
    // remain correct for it. Normally this is the first input; dedup can preserve
    // later inputs too when their pool is an exact prefix of the merged one.
    std::vector<bool> constIdentity(modules.size(), true);
    for (std::size_t i = 0; i < modules.size(); ++i)
    {
        const PARSE::Image &image = modules[i].image();
        constMap[i].resize(image.constants.size());
        for (dword local = 0; local < image.constants.size(); ++local)
        {
            const PARSE::Constant &constant = image.constants[local];
            const std::string key =
                constantKey(static_cast<byte>(constant.kind), constant.payload);
            const auto found = constantIndex.find(key);
            if (found != constantIndex.end())
            {
                constMap[i][local] = found->second;
                if (constMap[i][local] != local)
                    constIdentity[i] = false;
                continue;
            }
            if (out.constants.size() >= PARSE::MAX_STATIC_COUNT)
            {
                diagnostics.error("E045", {}, "merged CONST table exceeds 65536 entries");
                return false;
            }
            ASM::Constant merged;
            merged.value.kind = constant.kind;
            if (constant.kind == PARSE::ConstKind::string)
            {
                merged.value.bytes.assign(
                    reinterpret_cast<const char *>(constant.payload.data()),
                    constant.payload.size());
            }
            else
            {
                qword bits = 0;
                const std::size_t bytes =
                    constant.payload.size() < sizeof(bits) ? constant.payload.size()
                                                           : sizeof(bits);
                for (std::size_t k = 0; k < bytes; ++k)
                    bits |= static_cast<qword>(constant.payload[k]) << (8 * k);
                merged.value.bits = bits;
            }
            const dword index = static_cast<dword>(out.constants.size());
            out.constants.push_back(std::move(merged));
            constantIndex.emplace(key, index);
            constMap[i][local] = index;
            if (constMap[i][local] != local)
                constIdentity[i] = false;
        }
    }

    // --- resolve IMPORTS -----------------------------------------------------
    const std::set<std::string> forcedHost(options.hostImports.begin(),
                                           options.hostImports.end());
    struct HostImport
    {
        std::string name;
        dword nameConstant = NO_INDEX; // merged CONST index
        byte arity = 0;
    };
    std::vector<HostImport> hostImports;
    std::map<std::string, dword> hostImportByName;
    // Per module/import: merged FUNCS index (NO_INDEX = stays a host import)
    // and merged IMPORTS index (NO_INDEX = resolved to a module function).
    std::vector<std::vector<dword>> resolved(modules.size());
    std::vector<std::vector<dword>> importMap(modules.size());

    for (std::size_t i = 0; i < modules.size(); ++i)
    {
        const PARSE::Image &image = modules[i].image();
        resolved[i].assign(image.imports.size(), NO_INDEX);
        importMap[i].assign(image.imports.size(), NO_INDEX);
        for (dword local = 0; local < image.imports.size(); ++local)
        {
            const PARSE::Import &import = image.imports[local];
            std::string name;
            if (!stringConstant(modules[i], import.name, name))
            {
                diagnostics.error("E047", {}, "import name is not a string constant");
                return false;
            }

            // The host builtins read the current module's CONST table by index.
            // Only reject a module whose indices actually shift; a module whose
            // merged indices are identical keeps its constant pool layout.
            if (!options.allowConstShift && !constIdentity[i] &&
                (name == "const_addr" || name == "const_len"))
            {
                diagnostics.error(
                    "E043", {},
                    inputLabel(inputs, i) + " imports '" + name +
                        "' and its constant indices shift when merged "
                        "(pass --allow-const-shift to accept that risk)");
                continue;
            }

            bool conflict = false;
            if (forcedHost.find(name) == forcedHost.end())
            {
                const auto found = exports.find(name);
                if (found != exports.end() && found->second.module != i)
                {
                    if (found->second.arity != import.arity)
                    {
                        diagnostics.error(
                            "E042", {},
                            inputLabel(inputs, i) + ": import '" + name + "' arity " +
                                std::to_string(import.arity) + " conflicts with exported arity " +
                                std::to_string(found->second.arity) + " in " +
                                inputLabel(inputs, found->second.module));
                        conflict = true;
                    }
                    else
                    {
                        resolved[i][local] = found->second.global;
                        continue;
                    }
                }
            }
            if (conflict)
                continue;

            const auto existing = hostImportByName.find(name);
            if (existing != hostImportByName.end())
            {
                if (hostImports[existing->second].arity != import.arity)
                {
                    diagnostics.error(
                        "E042", {},
                        inputLabel(inputs, i) + ": import '" + name +
                            "' has conflicting arities across inputs");
                    continue;
                }
                importMap[i][local] = existing->second;
                continue;
            }
            if (hostImports.size() >= PARSE::MAX_STATIC_COUNT)
            {
                diagnostics.error("E045", {}, "merged IMPORTS table exceeds 65536 entries");
                return false;
            }
            const dword index = static_cast<dword>(hostImports.size());
            hostImports.push_back({name, constMap[i][import.name], import.arity});
            hostImportByName.emplace(name, index);
            importMap[i][local] = index;
        }
    }
    if (diagnostics.failed())
        return false;

    for (const HostImport &import : hostImports)
    {
        ASM::Import merged;
        merged.name = rawName(import.nameConstant);
        merged.arity = import.arity;
        out.imports.push_back(std::move(merged));
    }

    // --- FUNCS + CODE --------------------------------------------------------
    std::map<std::string, dword> functionNames;
    for (std::size_t i = 0; i < modules.size(); ++i)
    {
        const PARSE::Image &image = modules[i].image();
        for (dword local = 0; local < image.functions.size(); ++local)
        {
            const PARSE::Function &function = image.functions[local];
            dword nameIndex = NO_INDEX;
            std::string name;
            if (function.name != NO_INDEX)
            {
                if (!stringConstant(modules[i], function.name, name))
                {
                    diagnostics.error("E047", {}, "function name is not a string constant");
                    return false;
                }
                const bool exported =
                    (function.flags & PARSE::FUNC_FLAG_EXPORTED) != 0;
                const auto owner = functionNames.find(name);
                if (owner == functionNames.end())
                {
                    nameIndex = constMap[i][function.name];
                    functionNames.emplace(name, static_cast<dword>(out.functions.size()));
                }
                else if (exported)
                {
                    // The export table already rejected exported duplicates.
                    ASM::Function &previous = out.functions[owner->second];
                    previous.name.index = NO_INDEX;
                    previous.displayName = "anonymous";
                    nameIndex = constMap[i][function.name];
                    functionNames[name] = static_cast<dword>(out.functions.size());
                }
                // else: duplicate non-exported name -> keep this one anonymous
            }

            ASM::Function merged;
            merged.name = rawName(nameIndex);
            merged.arity = function.arity;
            merged.regs = function.regcnt;
            merged.flags = function.flags;
            merged.localCount = function.local;
            merged.displayName = nameIndex == NO_INDEX ? "anonymous" : name;

            if (local < image.debug.size() && function.dbgOffset != NO_INDEX)
            {
                const PARSE::DebugInfo &debug = image.debug[local];
                merged.lines.reserve(debug.lines.size());
                for (const PARSE::LineEntry &line : debug.lines)
                    merged.lines.push_back({line.pc, line.line, line.column});
                merged.locals.reserve(debug.locals.size());
                for (const PARSE::LocalEntry &entry : debug.locals)
                {
                    ASM::Local outLocal;
                    if (entry.name < constMap[i].size())
                        outLocal.name = rawName(constMap[i][entry.name]);
                    outLocal.slot = entry.slot;
                    outLocal.param =
                        (entry.flags & PARSE::LOCAL_FLAG_PARAMETER) != 0;
                    outLocal.startPc = entry.startPc;
                    outLocal.endPc = entry.endPc;
                    merged.locals.push_back(std::move(outLocal));
                }
            }

            const std::span<const byte> body = modules[i].text(local);
            if (body.size() % ISA::INSTRUCTION_SIZE != 0 ||
                body.size() / ISA::INSTRUCTION_SIZE != function.instr)
            {
                diagnostics.error("E047", {}, "function body length mismatch");
                return false;
            }
            merged.words.reserve(function.instr);
            for (dword k = 0; k < function.instr; ++k)
            {
                dword word = readWord(body, k);
                const byte opcode = static_cast<byte>(word & ISA::OPCODE_MASK);
                const dword operand = (word >> ISA::OPERAND2_SHIFT) & 0xFFFFu;
                if (opcode == ISA::call)
                {
                    if (operand >= image.functions.size())
                    {
                        diagnostics.error("E047", {}, "CALL index out of range");
                        return false;
                    }
                    const dword target = funcBase[i] + operand;
                    if (target > 0xFFFFu)
                    {
                        diagnostics.error("E045", {}, "merged CALL index exceeds 65535");
                        return false;
                    }
                    word = (word & 0x0000FFFFu) | (target << ISA::OPERAND2_SHIFT);
                }
                else if (opcode == ISA::hostcall)
                {
                    if (operand >= image.imports.size())
                    {
                        diagnostics.error("E047", {}, "HOSTCALL index out of range");
                        return false;
                    }
                    if (resolved[i][operand] != NO_INDEX)
                    {
                        const dword target = resolved[i][operand];
                        if (target > 0xFFFFu)
                        {
                            diagnostics.error("E045", {}, "merged CALL index exceeds 65535");
                            return false;
                        }
                        // opcode 0x60 -> 0x53; keep the destination register.
                        word = (word & 0x0000FF00u) | static_cast<dword>(ISA::call) |
                               (target << ISA::OPERAND2_SHIFT);
                    }
                    else
                    {
                        const dword index = importMap[i][operand];
                        if (index == NO_INDEX)
                        {
                            diagnostics.error("E047", {}, "unresolved import index");
                            return false;
                        }
                        word = (word & 0x0000FFFFu) |
                               (index << ISA::OPERAND2_SHIFT);
                    }
                }
                merged.words.push_back(word);
            }

            if (out.functions.size() >= PARSE::MAX_STATIC_COUNT)
            {
                diagnostics.error("E045", {}, "merged FUNCS table exceeds 65536 entries");
                return false;
            }
            out.functions.push_back(std::move(merged));
        }
    }

    // --- GLOBALS -------------------------------------------------------------
    std::map<std::string, dword> globalNames;
    for (std::size_t i = 0; i < modules.size(); ++i)
    {
        const PARSE::Image &image = modules[i].image();
        for (const PARSE::Global &global : image.globals)
        {
            ASM::Global merged;
            if (global.name != NO_INDEX)
            {
                std::string name;
                if (!stringConstant(modules[i], global.name, name))
                {
                    diagnostics.error("E047", {}, "global name is not a string constant");
                    return false;
                }
                if (globalNames.find(name) == globalNames.end())
                {
                    merged.name = rawName(constMap[i][global.name]);
                    globalNames.emplace(
                        std::move(name), static_cast<dword>(out.globals.size()));
                }
            }
            merged.isConst = (global.flags & PARSE::GLOBAL_FLAG_CONST) != 0;
            merged.hasInit = global.init != NO_INDEX;
            if (merged.hasInit)
                merged.initIndex = constMap[i][global.init];
            if (out.globals.size() >= PARSE::MAX_STATIC_COUNT)
            {
                diagnostics.error("E045", {}, "merged GLOBALS table exceeds 65536 entries");
                return false;
            }
            out.globals.push_back(std::move(merged));
        }
    }

    // --- META + entry --------------------------------------------------------
    const PARSE::Image &first = modules[0].image();
    std::string moduleName = options.moduleName;
    if (moduleName.empty() && !first.moduleName.empty())
        moduleName.assign(reinterpret_cast<const char *>(first.moduleName.data()),
                          first.moduleName.size());
    out.hasModule = !moduleName.empty();
    out.moduleName = std::move(moduleName);
    for (const PARSE::MetaEntry &meta : first.meta)
    {
        if (meta.key == PARSE::META_MODULE_NAME)
            continue;
        ASM::MetaEntry merged;
        merged.key = meta.key;
        merged.value.assign(reinterpret_cast<const char *>(meta.raw.data()),
                            meta.raw.size());
        out.meta.push_back(std::move(merged));
    }

    if (options.entryName.empty())
    {
        if (first.functions.empty())
        {
            diagnostics.error("E044", {}, "first input has no functions");
            return false;
        }
        out.entryFunction = funcBase[0] + modules[0].entryFunction();
    }
    else
    {
        std::vector<dword> matches;
        for (dword index = 0; index < out.functions.size(); ++index)
        {
            const dword nameIndex = out.functions[index].name.index;
            if (nameIndex >= out.constants.size())
                continue;
            const ASM::Constant &constant = out.constants[nameIndex];
            if (constant.value.kind != PARSE::ConstKind::string)
                continue;
            if (constant.value.bytes == options.entryName)
                matches.push_back(index);
        }
        if (matches.size() != 1)
        {
            diagnostics.error("E044", {},
                              matches.empty()
                                  ? "entry function '" + options.entryName + "' not found"
                                  : "entry function '" + options.entryName + "' is ambiguous");
            return false;
        }
        if (out.functions[matches[0]].arity != 0)
        {
            diagnostics.error("E044", {},
                              "entry function '" + options.entryName +
                                  "' must have arity 0");
            return false;
        }
        out.entryFunction = matches[0];
    }
    out.hasEntry = true;
    out.entry = rawName(out.entryFunction);

    // The emitter concatenates function bodies in FUNCS order.
    dword pc = 0;
    for (ASM::Function &function : out.functions)
    {
        function.entryPc = pc;
        pc += static_cast<dword>(function.words.size());
    }

    ASM::Options emitOptions;
    emitOptions.noDebug = options.noDebug;
    std::vector<ASM::ListingEntry> listing;
    if (!ASM::emitImage(out, emitOptions, outImage, listing, diagnostics))
        return false;

    // The authoritative loader/verifier is the final word on the result.
    Parse verify;
    int status = verify.load(outImage);
    if (status == PARSE::OK)
        status = verify.parse();
    if (status != PARSE::OK)
    {
        diagnostics.error("E046", {},
                          std::string("linked image failed verification: ") +
                              PARSE::errorText(status));
        outImage.clear();
        return false;
    }
    return true;
}
