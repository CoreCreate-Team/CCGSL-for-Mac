#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace ccgsl {
namespace javaLaunchDetail {

inline std::string tokenText(std::string value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    value = value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
        value = value.substr(1, value.size() - 2);
    return value;
}

inline bool takesJvmValue(const std::string& option)
{
    for (const char* name : {"-cp", "-classpath", "--class-path", "-p", "--module-path",
             "--upgrade-module-path", "--add-modules", "--limit-modules", "--add-reads",
             "--add-exports", "--add-opens", "--patch-module", "--enable-native-access",
             "--source"}) {
        if (option == name) return true;
    }
    return false;
}

inline bool isUserJvmOptionsFile(std::string file)
{
    file = tokenText(file);
    const auto separator = file.find_last_of("/\\");
    if (separator != std::string::npos) file = file.substr(separator + 1);
    std::transform(file.begin(), file.end(), file.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return file == "user_jvm_args.txt";
}

// Forge's win_args.txt supplies the main class; user_jvm_args.txt does not.
// Keep explicit main classes, -jar/-m, and custom launcher files working as
// before. This only decides the entry point; it does not expand or execute files.
inline bool argumentsSupplyEntryPoint(const std::vector<std::string>& args)
{
    bool valueNext = false;
    for (const auto& raw : args) {
        const auto arg = tokenText(raw);
        if (valueNext) { valueNext = false; continue; }
        if (arg.empty()) continue;
        if (arg == "-jar" || arg == "-m" || arg == "--module"
            || arg.rfind("--module=", 0) == 0) return true;
        if (arg.front() == '@') {
            if (!isUserJvmOptionsFile(arg.substr(1))) return true;
        } else if (takesJvmValue(arg)) {
            valueNext = true;
        } else if (arg.front() != '-') {
            return true;
        }
    }
    return false;
}

} // namespace javaLaunchDetail

inline std::vector<std::string> javaCoreEntryArguments(
    bool forgeFamily, const std::vector<std::string>& jvmArgs,
    const std::string& coreFile, bool passNoGui)
{
    std::vector<std::string> entry;
    if (!forgeFamily || !javaLaunchDetail::argumentsSupplyEntryPoint(jvmArgs)) {
        entry.push_back("-jar");
        entry.push_back(coreFile);
    }
    if (passNoGui) entry.push_back("nogui");
    return entry;
}

} // namespace ccgsl
