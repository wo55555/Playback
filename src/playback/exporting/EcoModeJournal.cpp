#include "playback/exporting/EcoModeJournal.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/ports/ProcessIdentity.h"
#include "playback/utils/PathUtils.h"

#include <cstdint>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>

namespace playback::exporting {

namespace {

constexpr std::string_view JournalPrefix = "eco-mode-restore-";
constexpr std::string_view JournalSuffix = ".marker";
constexpr std::string_view PartialSuffix = ".partial";

struct Journal {
    uint64_t              pid{};
    uint64_t              created{};
    std::filesystem::path host;
};

std::filesystem::path ownJournalPath(uint64_t pid) {
    std::string name;
    name.reserve(JournalPrefix.size() + 20 + JournalSuffix.size());
    name.append(JournalPrefix);
    name.append(std::to_string(pid));
    name.append(JournalSuffix);
    return utils::PathUtils::getSharedTempDir() / core::util::utf8ToPath(name);
}

bool isJournalName(std::string_view name) {
    return name.size() > JournalPrefix.size() + JournalSuffix.size() && name.starts_with(JournalPrefix)
        && name.ends_with(JournalSuffix);
}

bool readJournal(std::filesystem::path const& path, Journal& journal) {
    std::ifstream in(path, std::ios::binary);
    std::string   host;
    if (!(in >> journal.pid >> journal.created) || !std::getline(in >> std::ws, host)) return false;
    if (!host.empty() && host.back() == '\r') host.pop_back();
    journal.host = core::util::utf8ToPath(host);
    return !journal.host.empty();
}

} // namespace

bool writeEcoModeJournal() noexcept {
    try {
        auto const stamp = ports::processIdentity().currentProcess();
        if (!stamp || stamp->executablePath.empty()) return false;

        auto const            journal = ownJournalPath(stamp->pid);
        std::error_code       ec;
        std::filesystem::path partial  = journal;
        partial                        += core::util::utf8ToPath(PartialSuffix);
        std::filesystem::create_directories(journal.parent_path(), ec);

        {
            std::ofstream out(partial, std::ios::binary | std::ios::trunc);
            auto const    utf8 = core::util::pathToUtf8(stamp->executablePath);
            out << stamp->pid << ' ' << stamp->createdAt << '\n';
            out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
            out << '\n';
            out.flush();
            if (!out) {
                out.close();
                std::filesystem::remove(partial, ec);
                return false;
            }
        }

        std::filesystem::rename(partial, journal, ec);
        if (ec) {
            std::filesystem::remove(partial, ec);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

void clearEcoModeJournal() noexcept {
    try {
        auto const stamp = ports::processIdentity().currentProcess();
        if (!stamp) return;
        std::error_code ec;
        std::filesystem::remove(ownJournalPath(stamp->pid), ec);
    } catch (...) {}
}

std::vector<std::filesystem::path> findInterruptedEcoModeJournals() noexcept {
    std::vector<std::filesystem::path> interrupted;
    try {
        auto const stamp = ports::processIdentity().currentProcess();
        if (!stamp || stamp->executablePath.empty()) return interrupted;

        std::error_code ec;
        auto const      directory = utils::PathUtils::getSharedTempDir();
        for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
            auto const path = it->path();
            if (!isJournalName(core::util::pathToUtf8(path.filename()))) continue;

            Journal journal;
            if (!readJournal(path, journal)) {
                std::error_code removeEc;
                std::filesystem::remove(path, removeEc);
                continue;
            }
            // Another game install keeps its own Eco Mode setting.
            if (journal.host != stamp->executablePath
                || ports::processIdentity().isProcessRunning(journal.pid, journal.created)) {
                continue;
            }
            interrupted.push_back(path);
        }
    } catch (...) {}
    return interrupted;
}

void discardEcoModeJournals(std::vector<std::filesystem::path> const& journals) noexcept {
    for (auto const& path : journals) {
        try {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        } catch (...) {}
    }
}

} // namespace playback::exporting
