#pragma once
// ===========================================================================
// JobIO.h — the binary reader / writer behind the worker job files
// (TetMeshJob: meshing, Fill3DJob: the 3D fill). Standard C++ only.
//
// FORMAT: fields one after another, no padding, little-endian (x64). A list
// is a uint64 count then its elements; a string is a uint32 length then UTF-8
// bytes; a flag is one byte, 0 or 1. Structs are always written field by
// field, never as raw memory, so the layout doesn't depend on the compiler.
//
// The reader never trusts a count: a list or string longer than what is left
// of the file is refused BEFORE any memory is allocated for it, so a small
// damaged file can't ask for gigabytes. The first failure sticks (ok() stays
// false and later reads do nothing), so callers read a whole block and check
// once.
// ===========================================================================

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

namespace JobIO
{
    constexpr uint32_t kMaxString = 1u << 16;

    // Writes `path`.part; Finish() renames it to `path`, so a process that
    // dies half way never leaves something that looks like a finished file.
    class Writer
    {
    public:
        explicit Writer(const std::filesystem::path& path) : m_path(path), m_part(path)
        {
            m_part += ".part";
            m_f.open(m_part, std::ios::binary | std::ios::trunc);
        }
        bool ok() const { return (bool)m_f; }

        template <class T> void Put(const T& v)
        {
            static_assert(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>, "write structs field by field");
            m_f.write(reinterpret_cast<const char*>(&v), sizeof(T));
        }
        void PutFlag(bool b) { Put<uint8_t>(b ? 1 : 0); }
        void PutCount(size_t n) { Put<uint64_t>((uint64_t)n); }
        template <class T> void PutVec(const std::vector<T>& v)
        {
            static_assert(std::is_arithmetic_v<T>, "write structs field by field");
            PutCount(v.size());
            if (!v.empty())
                m_f.write(reinterpret_cast<const char*>(v.data()), (std::streamsize)(v.size() * sizeof(T)));
        }
        void PutString(const std::string& s)
        {
            const uint32_t n = (uint32_t)std::min<size_t>(s.size(), kMaxString);
            Put(n);
            m_f.write(s.data(), (std::streamsize)n);
        }

        // Close and move into place. `what` names the file in the message.
        bool Finish(const char* what, std::string& error)
        {
            m_f.close();
            if (!m_f)
            {
                error = std::string("Could not write the ") + what + " (disk full?).";
                return false;
            }
            std::error_code ec;
            std::filesystem::rename(m_part, m_path, ec);   // replaces an existing file
            if (ec)
            {
                error = std::string("Could not finalise the ") + what + ": " + ec.message();
                return false;
            }
            return true;
        }

    private:
        std::filesystem::path m_path, m_part;
        std::ofstream         m_f;
    };

    class Reader
    {
    public:
        explicit Reader(const std::filesystem::path& path) : m_f(path, std::ios::binary)
        {
            std::error_code ec;
            const auto size = std::filesystem::file_size(path, ec);
            m_ok = (bool)m_f && !ec;
            m_left = m_ok ? (uint64_t)size : 0;
        }
        bool     ok() const { return m_ok; }
        uint64_t left() const { return m_left; }   // bytes not read yet
        void     Fail() { m_ok = false; }

        template <class T> bool Get(T& v)
        {
            static_assert(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>, "read structs field by field");
            return Raw(&v, sizeof(T));
        }
        bool GetFlag(bool& b)
        {
            uint8_t v = 0;
            if (Get(v) && v > 1) m_ok = false;
            b = m_ok && v == 1;
            return m_ok;
        }
        // The count of a list whose elements take at least `minBytes` each.
        bool GetCount(size_t& n, size_t minBytes)
        {
            uint64_t c = 0;
            n = 0;
            if (!Get(c)) return false;
            if (c > m_left / std::max<size_t>(1, minBytes)) return m_ok = false;
            n = (size_t)c;
            return true;
        }
        template <class T> bool GetVec(std::vector<T>& v)
        {
            static_assert(std::is_arithmetic_v<T>, "read structs field by field");
            size_t n = 0;
            v.clear();
            if (!GetCount(n, sizeof(T))) return false;
            v.resize(n);
            return n == 0 || Raw(v.data(), n * sizeof(T));
        }
        bool GetString(std::string& s)
        {
            uint32_t n = 0;
            s.clear();
            if (!Get(n)) return false;
            if (n > kMaxString || n > m_left) return m_ok = false;
            s.resize(n);
            return n == 0 || Raw(s.data(), n);
        }

    private:
        bool Raw(void* p, size_t bytes)
        {
            if (!m_ok || bytes > m_left) return m_ok = false;
            m_f.read(static_cast<char*>(p), (std::streamsize)bytes);
            if (!m_f) return m_ok = false;
            m_left -= bytes;
            return true;
        }

        std::ifstream m_f;
        uint64_t      m_left = 0;
        bool          m_ok = false;
    };
}
