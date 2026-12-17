#ifndef CLUSTER_TOOLS_APP_FORWARDER_TC_CAPTURE_H
#define CLUSTER_TOOLS_APP_FORWARDER_TC_CAPTURE_H

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

#include "common/Sha256.h"

// TcCapture - the frame capture of ct_forwarder_tc_capture (T1-F re-sends; never
// published: publish.yml refuses every ct_forwarder_tc_* name). ForwarderAgent includes this header and calls it only
// under CT_FORWARDER_TC_CAPTURE, so the production ct-forwarder's drain path is unchanged.
//
// Every template 9 / 10 frame the agent offered to the ME with a positive result is written byte for byte to
// <dir>/<n>.bin (n = 1, 2, ...; a restarted process continues after the highest existing file), and one line is
// appended to <dir>/sidecar.txt:
//   n template commandIdHigh commandIdLow kind dispatchSeq sha256
// template 10: the ids of the frame's FIRST entry (commandIdLow = its idLowFloor), kind 3, dispatchSeq = the frame's
// releaseSeq; the frame's other entries are in the .bin. sha256 is the hex SHA-256 of the .bin (the
// re-send input is pinned by it). The .bin is complete and closed before its sidecar line is written and flushed, so
// a SIGKILL never leaves a line naming a partial frame. Duty-thread blocking I/O: acceptable in a test build only.

namespace cluster_tools { namespace app { namespace forwarder {

using common::Sha256;

class TcCapture
{
public:
    TcCapture() = default;
    TcCapture(const TcCapture &) = delete;
    TcCapture &operator=(const TcCapture &) = delete;
    ~TcCapture()
    {
        if (nullptr != m_sidecar)
        {
            std::fclose(m_sidecar);
        }
    }

    // dir = FWD_CAPTURE_DIR (strict: missing, empty, relative or not a writable directory is refused; no default).
    bool open(const char *dir, std::string &error)
    {
        if (nullptr == dir || '\0' == dir[0])
        {
            error = "FWD_CAPTURE_DIR is required by ct_forwarder_tc_capture (no default)";
            return false;
        }
        if ('/' != dir[0])
        {
            error = std::string("FWD_CAPTURE_DIR must be an absolute path, got '") + dir + "'";
            return false;
        }
        struct stat st{};
        if (0 != ::stat(dir, &st) || !S_ISDIR(st.st_mode) || 0 != ::access(dir, W_OK))
        {
            error = std::string("FWD_CAPTURE_DIR '") + dir + "' is not a writable directory";
            return false;
        }
        m_dir = dir;
        // continue after the highest existing <n>.bin (a restarted fwdA keeps the earlier frames)
        m_next = 1;
        while (0 == ::access(binPath(m_next).c_str(), F_OK))
        {
            m_next++;
        }
        const std::string sidecar = m_dir + "/sidecar.txt";
        m_sidecar = std::fopen(sidecar.c_str(), "a");
        if (nullptr == m_sidecar)
        {
            error = "cannot open " + sidecar + ": " + std::strerror(errno);
            return false;
        }
        return true;
    }

    const std::string &dir() const noexcept { return m_dir; }
    std::uint64_t next() const noexcept { return m_next; }

    bool write(const std::uint8_t *frame, std::size_t length, unsigned templateId, std::int64_t commandIdHigh,
        std::int64_t commandIdLow, unsigned kind, std::int64_t dispatchSeq, std::string &error)
    {
        const std::uint64_t n = m_next++;
        const std::string path = binPath(n);
        std::FILE *f = std::fopen(path.c_str(), "wb");
        if (nullptr == f)
        {
            error = "cannot create " + path + ": " + std::strerror(errno);
            return false;
        }
        const bool written = length == std::fwrite(frame, 1, length, f);
        if (0 != std::fclose(f) || !written)
        {
            error = "short write of " + path;
            return false;
        }
        const std::string sha = Sha256::hex(frame, length);
        if (std::fprintf(m_sidecar, "%llu %u %lld %lld %u %lld %s\n", static_cast<unsigned long long>(n), templateId,
                static_cast<long long>(commandIdHigh), static_cast<long long>(commandIdLow), kind,
                static_cast<long long>(dispatchSeq), sha.c_str()) < 0 ||
            0 != std::fflush(m_sidecar))
        {
            error = "cannot append to " + m_dir + "/sidecar.txt";
            return false;
        }
        return true;
    }

private:
    std::string binPath(std::uint64_t n) const { return m_dir + "/" + std::to_string(n) + ".bin"; }

    std::string m_dir;
    std::uint64_t m_next = 1;
    std::FILE *m_sidecar = nullptr;
};

}}}

#endif
