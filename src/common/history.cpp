// SPDX-License-Identifier: GPL-3.0-only
#include "common/history.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <unordered_map>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "common/util.h"

namespace mz {

std::string history_dir()
{
    const char* env = getenv("MESHZERO_STATE_DIR");
    return env && env[0] ? env : "/var/lib/meshzero";
}

std::string history_path()
{
    return history_dir() + "/messages.log";
}

HistoryWriter::HistoryWriter(std::string path, size_t max_bytes) : path_(std::move(path)), max_bytes_(max_bytes) {}

void HistoryWriter::write_line(const std::string& line)
{
    struct stat st {};
    if (stat(path_.c_str(), &st) == 0 && static_cast<size_t>(st.st_size) > max_bytes_) {
        rename(path_.c_str(), (path_ + ".1").c_str());
    }
    // Messages are private: the file is for the service and its group. The
    // mode is set once, when the file is created, whatever the umask says.
    int fd = open(path_.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        fd = open(path_.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0640);
        if (fd >= 0) fchmod(fd, 0640);
    }
    if (fd < 0) return;
    size_t done = 0;
    while (done < line.size()) {
        const ssize_t n = write(fd, line.data() + done, line.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }
    close(fd);
}

void HistoryWriter::append(const StoredMsg& m)
{
    const unsigned flags = (m.outgoing ? 1u : 0u) | (m.pki ? 2u : 0u) | (m.emoji ? 4u : 0u);
    char head[160];
    snprintf(head, sizeof(head), "M\t%u\t%u\t%u\t%u\t%u\t%u\t%u\t%d\t%d\t%d\t%u\t", m.ts, m.id, m.from, m.to,
             static_cast<unsigned>(m.channel), flags, m.reply_id, static_cast<int>(m.snr * 4), m.rssi, m.hops,
             static_cast<unsigned>(m.ack));
    write_line(std::string(head) + escape_field(m.text) + "\n");
}

void HistoryWriter::append_ack(uint32_t id, AckState state, int error)
{
    char line[64];
    snprintf(line, sizeof(line), "A\t%u\t%u\t%d\n", id, static_cast<unsigned>(state), error);
    write_line(line);
}

static void load_file(const std::string& path, std::vector<StoredMsg>& out, std::unordered_map<uint32_t, size_t>& outgoing)
{
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        const std::vector<std::string> f = split(line, '\t');
        if (f.size() >= 13 && f[0] == "M") {
            StoredMsg m;
            m.ts                 = static_cast<uint32_t>(strtoul(f[1].c_str(), nullptr, 10));
            m.id                 = static_cast<uint32_t>(strtoul(f[2].c_str(), nullptr, 10));
            m.from               = static_cast<uint32_t>(strtoul(f[3].c_str(), nullptr, 10));
            m.to                 = static_cast<uint32_t>(strtoul(f[4].c_str(), nullptr, 10));
            m.channel            = static_cast<uint8_t>(strtoul(f[5].c_str(), nullptr, 10));
            const unsigned flags = static_cast<unsigned>(strtoul(f[6].c_str(), nullptr, 10));
            m.outgoing           = (flags & 1u) != 0;
            m.pki                = (flags & 2u) != 0;
            m.emoji              = (flags & 4u) != 0;
            m.reply_id           = static_cast<uint32_t>(strtoul(f[7].c_str(), nullptr, 10));
            m.snr                = static_cast<float>(atoi(f[8].c_str())) / 4.0f;
            m.rssi               = atoi(f[9].c_str());
            m.hops               = atoi(f[10].c_str());
            m.ack                = static_cast<AckState>(atoi(f[11].c_str()));
            m.text               = unescape_field(f[12]);
            if (m.outgoing && m.id != 0) outgoing[m.id] = out.size();
            out.push_back(std::move(m));
        } else if (f.size() >= 4 && f[0] == "A") {
            const uint32_t id = static_cast<uint32_t>(strtoul(f[1].c_str(), nullptr, 10));
            const auto it     = outgoing.find(id);
            if (it == outgoing.end()) continue;
            StoredMsg& m         = out[it->second];
            const AckState state = static_cast<AckState>(atoi(f[2].c_str()));
            // A real acknowledgement is final; never downgrade it.
            if (m.ack == AckState::Acked) continue;
            m.ack       = state;
            m.ack_error = atoi(f[3].c_str());
        }
    }
}

std::vector<StoredMsg> history_load(const std::string& path)
{
    std::vector<StoredMsg> out;
    std::unordered_map<uint32_t, size_t> outgoing;
    load_file(path + ".1", out, outgoing);
    load_file(path, out, outgoing);
    return out;
}

}  // namespace mz
