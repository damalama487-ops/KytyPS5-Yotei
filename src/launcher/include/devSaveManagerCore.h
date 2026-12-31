// Modified 2026-12-20: M00-A/B/C Save Manager core hardening + SceneMemory classifier (GPL-2.0-only).
#ifndef DEV_SAVE_MANAGER_CORE_H
#define DEV_SAVE_MANAGER_CORE_H

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace DevSaveCore {

inline constexpr std::string_view TITLE_ID             = "PPSA26344";
inline constexpr std::string_view USER_ID_DIR          = "1000";
inline constexpr std::string_view SAVE_ROOT_NAME       = "_SaveData";
inline constexpr std::string_view PROFILES_ROOT_NAME   = "_SaveDataProfiles";
inline constexpr std::string_view BACKUP_ORIGINAL_NAME = "_backup_original";
inline constexpr std::string_view BACKUP_LAST_NAME     = "_backup_last";
inline constexpr std::string_view STAGING_EXTRACT_NAME = "_staging_extract";
inline constexpr std::string_view BACKUP_MANIFEST_NAME = "_backup_manifest.json";
inline constexpr std::string_view TXN_STATE_NAME       = "_txn_state.json";
inline constexpr std::string_view LOCK_FILE_NAME       = ".save_manager.lock";
inline constexpr std::string_view SCE_SDMEMORY_NAME    = "sce_sdmemory";

// ABI constraints from libs/libSaveData.cpp (ASTRA-63 M00-C specification).
inline constexpr uint64_t PARAM_BIN_EXACT_BYTES = 1328u;
inline constexpr uint64_t MEMORY_DAT_MIN_BYTES  = 1u;
inline constexpr uint64_t MEMORY_DAT_MAX_BYTES  = 33554432u; // 32 MiB
inline constexpr size_t   MAX_ZIP_ENTRIES       = 256u;
inline constexpr uint64_t MAX_ZIP_TOTAL_BYTES   = 64ull * 1024ull * 1024ull;

enum class SaveTreeKind {
	Missing,
	Empty,
	Slots,
	SceneMemory,
	Mixed,
	Unknown,
	Error,
};

inline const char* SaveTreeKindToString(SaveTreeKind kind) {
	switch (kind) {
		case SaveTreeKind::Missing: return "missing";
		case SaveTreeKind::Empty: return "empty";
		case SaveTreeKind::Slots: return "slots";
		case SaveTreeKind::SceneMemory: return "scene_memory";
		case SaveTreeKind::Mixed: return "mixed";
		case SaveTreeKind::Unknown: return "unknown";
		case SaveTreeKind::Error: return "error";
	}
	return "error";
}

inline bool ParseSaveTreeKind(std::string_view s, SaveTreeKind& out) {
	if (s == "slots") { out = SaveTreeKind::Slots; return true; }
	if (s == "scene_memory") { out = SaveTreeKind::SceneMemory; return true; }
	if (s == "mixed") { out = SaveTreeKind::Mixed; return true; }
	if (s == "empty") { out = SaveTreeKind::Empty; return true; }
	return false;
}

inline bool IsRecognizedNonEmptyKind(SaveTreeKind k) {
	return k == SaveTreeKind::Slots || k == SaveTreeKind::SceneMemory || k == SaveTreeKind::Mixed;
}

struct ManifestEntry {
	std::string rel_path;
	uint64_t    size   = 0;
	std::string sha256;
};

struct Manifest {
	int                        format_version = 3;
	std::string                title_id;
	SaveTreeKind               tree_kind      = SaveTreeKind::Unknown;
	int                        slot_count     = 0;
	bool                       complete       = false;
	std::string                tree_sha256;
	std::vector<ManifestEntry> files;
};

struct TreeClassification {
	SaveTreeKind kind              = SaveTreeKind::Error;
	int          slot_count        = 0;
	bool         has_scene_memory  = false;
	uint64_t     total_bytes       = 0;
	size_t       file_count        = 0;
	std::string  tree_sha256;
	std::string  detail;
};

// Optional fault-injection hooks used strictly by M00 verification tests (null/default in production).
struct FaultHooks {
	std::function<bool(const std::filesystem::path&)> fail_copy_file;
	std::function<bool(std::string_view)>             fail_write_journal_stage;
	std::function<bool()>                             fail_after_rename_active_to_prev;
	std::function<bool()>                             fail_rename_staging_to_active;
	std::function<bool()>                             fail_rollback_rename;
	std::function<bool()>                             fail_post_verify;
};

// Minimal self-contained SHA-256 (FIPS 180-4) for manifest & tree verification.
class Sha256 {
public:
	Sha256() { Reset(); }

	void Reset() {
		m_state = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
		           0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
		m_bit_len = 0;
		m_buf_len = 0;
	}

	void Update(const uint8_t* data, size_t len) {
		for (size_t i = 0; i < len; ++i) {
			m_buf[m_buf_len++] = data[i];
			if (m_buf_len == 64) {
				Transform(m_buf.data());
				m_bit_len += 512;
				m_buf_len = 0;
			}
		}
	}

	void UpdateStr(std::string_view s) {
		Update(reinterpret_cast<const uint8_t*>(s.data()), s.size());
	}

	[[nodiscard]] std::string FinalHex() {
		m_bit_len += static_cast<uint64_t>(m_buf_len) * 8u;
		m_buf[m_buf_len++] = 0x80u;
		if (m_buf_len > 56) {
			while (m_buf_len < 64) m_buf[m_buf_len++] = 0;
			Transform(m_buf.data());
			m_buf_len = 0;
		}
		while (m_buf_len < 56) m_buf[m_buf_len++] = 0;
		for (int i = 7; i >= 0; --i) {
			m_buf[m_buf_len++] = static_cast<uint8_t>((m_bit_len >> (i * 8)) & 0xffu);
		}
		Transform(m_buf.data());

		static constexpr char HEX[] = "0123456789abcdef";
		std::string out(64, '0');
		for (size_t i = 0; i < 8; ++i) {
			const uint32_t v = m_state[i];
			for (size_t j = 0; j < 8; ++j) {
				out[i * 8 + j] = HEX[(v >> ((7 - j) * 4)) & 0xfu];
			}
		}
		return out;
	}

private:
	static constexpr uint32_t RotR(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

	void Transform(const uint8_t* block) {
		static constexpr std::array<uint32_t, 64> K = {
		    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
		    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
		    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
		    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
		    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
		    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
		    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
		uint32_t w[64] {};
		for (size_t i = 0; i < 16; ++i) {
			w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
			       (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
		}
		for (size_t i = 16; i < 64; ++i) {
			const uint32_t s0 = RotR(w[i - 15], 7) ^ RotR(w[i - 15], 18) ^ (w[i - 15] >> 3);
			const uint32_t s1 = RotR(w[i - 2], 17) ^ RotR(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i]              = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = m_state[0], b = m_state[1], c = m_state[2], d = m_state[3];
		uint32_t e = m_state[4], f = m_state[5], g = m_state[6], h = m_state[7];
		for (size_t i = 0; i < 64; ++i) {
			const uint32_t S1    = RotR(e, 6) ^ RotR(e, 11) ^ RotR(e, 25);
			const uint32_t ch    = (e & f) ^ ((~e) & g);
			const uint32_t temp1 = h + S1 + ch + K[i] + w[i];
			const uint32_t S0    = RotR(a, 2) ^ RotR(a, 13) ^ RotR(a, 22);
			const uint32_t maj   = (a & b) ^ (a & c) ^ (b & c);
			const uint32_t temp2 = S0 + maj;
			h = g; g = f; f = e; e = d + temp1;
			d = c; c = b; b = a; a = temp1 + temp2;
		}
		m_state[0] += a; m_state[1] += b; m_state[2] += c; m_state[3] += d;
		m_state[4] += e; m_state[5] += f; m_state[6] += g; m_state[7] += h;
	}

	std::array<uint32_t, 8> m_state {};
	uint64_t                m_bit_len = 0;
	std::array<uint8_t, 64> m_buf {};
	size_t                  m_buf_len = 0;
};

inline std::string ToLowerAscii(std::string_view s) {
	std::string out(s);
	for (char& ch: out) {
		if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
	}
	return out;
}

inline bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
	return ToLowerAscii(a) == ToLowerAscii(b);
}

inline bool StartsWithIgnoreCase(std::string_view s, std::string_view prefix) {
	return s.size() >= prefix.size() && ToLowerAscii(s.substr(0, prefix.size())) == ToLowerAscii(prefix);
}

inline bool ContainsIgnoreCase(std::string_view s, std::string_view needle) {
	return ToLowerAscii(s).find(ToLowerAscii(needle)) != std::string::npos;
}

inline bool IsSlotEntryName(std::string_view name) {
	return StartsWithIgnoreCase(name, "suckerpunchAuto") || StartsWithIgnoreCase(name, "suckerpunchUser");
}

inline bool IsKeepMetadataName(std::string_view name) {
	return EqualsIgnoreCase(name, SCE_SDMEMORY_NAME);
}

inline bool IsReservedInternalName(std::string_view name) {
	return StartsWithIgnoreCase(name, "_backup_") || StartsWithIgnoreCase(name, "_pre_restore_") ||
	       StartsWithIgnoreCase(name, "_txn_") || EqualsIgnoreCase(name, STAGING_EXTRACT_NAME) ||
	       EqualsIgnoreCase(name, TXN_STATE_NAME) || EqualsIgnoreCase(name, LOCK_FILE_NAME) ||
	       ContainsIgnoreCase(name, ".__staging_") || ContainsIgnoreCase(name, ".__prev_") ||
	       ContainsIgnoreCase(name, ".__staging__") || ContainsIgnoreCase(name, ".__prev__");
}

inline bool IsValidProfileName(std::string_view raw_name, bool allow_internal = false) {
	size_t b = 0, e = raw_name.size();
	while (b < e && (raw_name[b] == ' ' || raw_name[b] == '\t' || raw_name[b] == '\r' || raw_name[b] == '\n')) ++b;
	while (e > b && (raw_name[e - 1] == ' ' || raw_name[e - 1] == '\t' || raw_name[e - 1] == '\r' || raw_name[e - 1] == '\n')) --e;
	const std::string_view name = raw_name.substr(b, e - b);
	if (name.empty() || name == "." || name == ".." || name.front() == '.') {
		return false;
	}
	if (!allow_internal && IsReservedInternalName(name)) {
		return false;
	}
	static constexpr std::string_view FORBIDDEN = "/\\:*?\"<>|";
	for (char ch: name) {
		if (static_cast<unsigned char>(ch) < 32u || FORBIDDEN.find(ch) != std::string_view::npos) {
			return false;
		}
	}
	if (name.find("..") != std::string_view::npos) {
		return false;
	}
	return true;
}

inline bool IsReparseOrSymlink(const std::filesystem::path& p) {
	std::error_code ec;
	const auto st = std::filesystem::symlink_status(p, ec);
	if (!ec && st.type() == std::filesystem::file_type::symlink) {
		return true;
	}
#if defined(_WIN32)
	const DWORD attrs = GetFileAttributesW(p.c_str());
	if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
		return true;
	}
#endif
	return false;
}

// Checks p and EVERY parent up to the filesystem root for symlinks/junctions (no following links).
inline bool HasReparseOnAnyAncestor(const std::filesystem::path& p) {
	std::error_code ec;
	std::filesystem::path abs = std::filesystem::absolute(p, ec);
	if (ec) abs = p;
	auto cur = abs.lexically_normal();
	for (int depth = 0; depth < 128 && !cur.empty(); ++depth) {
		if (IsReparseOrSymlink(cur)) return true;
		const auto parent = cur.parent_path();
		if (parent == cur) break;
		cur = parent;
	}
	return false;
}

inline bool HasReparseOnPathWithin(const std::filesystem::path& allowed_root, const std::filesystem::path& p) {
	if (HasReparseOnAnyAncestor(allowed_root)) return true;
	if (IsReparseOrSymlink(p)) return true;
	const auto root_lex = allowed_root.lexically_normal();
	auto       cur      = p.lexically_normal();
	for (int depth = 0; depth < 64 && !cur.empty() && cur != cur.parent_path(); ++depth) {
		if (IsReparseOrSymlink(cur)) return true;
		if (cur == root_lex) break;
		cur = cur.parent_path();
	}
	return false;
}

inline std::string NormalizeLexicalPath(const std::filesystem::path& p) {
	std::error_code ec;
	std::filesystem::path abs = std::filesystem::absolute(p, ec);
	if (ec) abs = p;
	std::string s = abs.lexically_normal().generic_string();
	while (s.size() > 1 && s.back() == '/') {
		if (s.size() == 3 && s[1] == ':') break;
		s.pop_back();
	}
	return s;
}

inline bool HasTraversalSegment(const std::filesystem::path& p) {
	for (const auto& part: p) {
		if (part == "..") return true;
	}
	return false;
}

inline bool IsPathStrictlyInside(const std::filesystem::path& root, const std::filesystem::path& candidate) {
	if (root.empty() || candidate.empty() || HasTraversalSegment(candidate)) {
		return false;
	}
	std::string r = NormalizeLexicalPath(root);
	std::string c = NormalizeLexicalPath(candidate);
#if defined(_WIN32)
	r = ToLowerAscii(r);
	c = ToLowerAscii(c);
#endif
	if (r.empty() || c.empty() || r == c) return false;
	if (r.back() != '/') r.push_back('/');
	return c.size() > r.size() && c.compare(0, r.size(), r) == 0;
}

inline bool IsDirectChildOf(const std::filesystem::path& parent, const std::filesystem::path& candidate) {
	if (!IsPathStrictlyInside(parent, candidate)) return false;
	std::string p1 = NormalizeLexicalPath(parent);
	std::string p2 = NormalizeLexicalPath(candidate.parent_path());
#if defined(_WIN32)
	p1 = ToLowerAscii(p1);
	p2 = ToLowerAscii(p2);
#endif
	return p1 == p2;
}

inline bool PathsOverlap(const std::filesystem::path& a_in, const std::filesystem::path& b_in) {
	std::string a = NormalizeLexicalPath(a_in);
	std::string b = NormalizeLexicalPath(b_in);
#if defined(_WIN32)
	a = ToLowerAscii(a);
	b = ToLowerAscii(b);
#endif
	if (a.empty() || b.empty()) return false;
	if (a == b) return true;
	const std::string pa = a.back() == '/' ? a : (a + "/");
	const std::string pb = b.back() == '/' ? b : (b + "/");
	return b.starts_with(pa) || a.starts_with(pb);
}

// Cross-process exclusive lock covering BOTH _SaveData and _SaveDataProfiles.
// Rejects symlinks/junctions on lock parent and lock file itself.
class ScopedProcessLock {
public:
	ScopedProcessLock() = default;
	~ScopedProcessLock() { Unlock(); }
	ScopedProcessLock(const ScopedProcessLock&) = delete;
	ScopedProcessLock& operator=(const ScopedProcessLock&) = delete;

	bool IsLocked() const { return m_locked; }

	bool Acquire(const std::filesystem::path& lock_path, std::string* error_out) {
		if (m_locked) return true;
		if (HasReparseOnAnyAncestor(lock_path.parent_path()) || IsReparseOrSymlink(lock_path)) {
			if (error_out) *error_out = "Refused lock file on symlink/junction path: " + lock_path.string();
			return false;
		}
		std::error_code ec;
		std::filesystem::create_directories(lock_path.parent_path(), ec);
		if (ec) {
			if (error_out) *error_out = "Failed to create lock directory: " + lock_path.parent_path().string();
			return false;
		}
		if (IsReparseOrSymlink(lock_path)) {
			if (error_out) *error_out = "Refused symlink/junction lock file: " + lock_path.string();
			return false;
		}
#if defined(_WIN32)
		m_handle = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0 /* exclusive */, nullptr,
		                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		if (m_handle == INVALID_HANDLE_VALUE) {
			if (error_out) *error_out = "Save manager is locked by another process (" + lock_path.string() + ").";
			return false;
		}
		m_locked = true;
		return true;
#else
		int flags = O_CREAT | O_RDWR;
#ifdef O_NOFOLLOW
		flags |= O_NOFOLLOW;
#endif
		m_fd = ::open(lock_path.c_str(), flags, 0644);
		if (m_fd < 0) {
			if (error_out) *error_out = "Failed to open lock file: " + lock_path.string();
			return false;
		}
		if (::flock(m_fd, LOCK_EX | LOCK_NB) != 0) {
			::close(m_fd);
			m_fd = -1;
			if (error_out) *error_out = "Save manager is locked by another process (" + lock_path.string() + ").";
			return false;
		}
		m_locked = true;
		return true;
#endif
	}

	void Unlock() {
		if (!m_locked) return;
#if defined(_WIN32)
		if (m_handle != INVALID_HANDLE_VALUE) {
			CloseHandle(m_handle);
			m_handle = INVALID_HANDLE_VALUE;
		}
#else
		if (m_fd >= 0) {
			::flock(m_fd, LOCK_UN);
			::close(m_fd);
			m_fd = -1;
		}
#endif
		m_locked = false;
	}

private:
	bool m_locked = false;
#if defined(_WIN32)
	HANDLE m_handle = INVALID_HANDLE_VALUE;
#else
	int m_fd = -1;
#endif
};

inline std::string UniqueTag() {
	static std::atomic<uint64_t> seq {0};
	const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
	                        std::chrono::system_clock::now().time_since_epoch())
	                        .count();
	const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1u;
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%lld_%llu", static_cast<long long>(now_ms), static_cast<unsigned long long>(n));
	return buf;
}

inline std::string ComputeTreeSha256(const std::vector<ManifestEntry>& sorted_files) {
	Sha256 sha;
	for (const auto& f: sorted_files) {
		sha.UpdateStr(f.rel_path);
		sha.UpdateStr("\x1f");
		sha.UpdateStr(std::to_string(f.size));
		sha.UpdateStr("\x1f");
		sha.UpdateStr(f.sha256);
		sha.UpdateStr("\n");
	}
	return sha.FinalHex();
}

inline bool ComputeFileSha256(const std::filesystem::path& file_path, uint64_t& size_out, std::string& hex_out,
                              std::string* error_out) {
	if (IsReparseOrSymlink(file_path)) {
		if (error_out) *error_out = "Refused to hash symlink/reparse point: " + file_path.string();
		return false;
	}
	std::ifstream in(file_path, std::ios::binary);
	if (!in) {
		if (error_out) *error_out = "Failed to open file for hashing: " + file_path.string();
		return false;
	}
	Sha256   sha;
	uint8_t  buf[65536];
	uint64_t total = 0;
	while (in) {
		in.read(reinterpret_cast<char*>(buf), sizeof(buf));
		const auto got = static_cast<size_t>(in.gcount());
		if (got > 0) {
			sha.Update(buf, got);
			total += got;
		}
	}
	if (!in.eof()) {
		if (error_out) *error_out = "I/O error while hashing file: " + file_path.string();
		return false;
	}
	size_out = total;
	hex_out  = sha.FinalHex();
	return true;
}

// Strict directory inventory distinguishing Missing vs Empty vs Error; rejects any symlink/junction or stat/iter error.
inline bool InventoryRegularFilesStrict(const std::filesystem::path& dir_path,
                                        std::vector<ManifestEntry>&  files_out,
                                        bool&                        existed_out,
                                        std::string*                 error_out) {
	files_out.clear();
	existed_out = false;
	std::error_code ec;
	const auto root_st = std::filesystem::symlink_status(dir_path, ec);
	if (ec) {
		if (ec == std::errc::no_such_file_or_directory) {
			return true; // Missing
		}
		if (error_out) *error_out = "Failed to stat directory " + dir_path.string() + ": " + ec.message();
		return false;
	}
	if (root_st.type() == std::filesystem::file_type::not_found) {
		return true; // Missing
	}
	existed_out = true;
	if (IsReparseOrSymlink(dir_path) || !std::filesystem::is_directory(root_st)) {
		if (error_out) *error_out = "Path is not a regular directory (file or symlink/junction): " + dir_path.string();
		return false;
	}

	std::set<std::string>              seen_lower;
	std::vector<std::filesystem::path> stack {dir_path};
	while (!stack.empty()) {
		const auto cur = stack.back();
		stack.pop_back();
		ec.clear();
		std::filesystem::directory_iterator it(cur, ec);
		if (ec) {
			if (error_out) *error_out = "Failed to open directory " + cur.string() + ": " + ec.message();
			return false;
		}
		std::filesystem::directory_iterator end;
		while (it != end) {
			const auto& p = it->path();
			if (IsReparseOrSymlink(p)) {
				if (error_out) *error_out = "Unexpected symlink/junction inside save tree: " + p.string();
				return false;
			}
			const auto rel = std::filesystem::relative(p, dir_path, ec).generic_string();
			if (ec || rel.empty()) {
				if (error_out) *error_out = "Failed to resolve relative path for " + p.string();
				return false;
			}
			const auto st = std::filesystem::symlink_status(p, ec);
			if (ec) {
				if (error_out) *error_out = "Failed to stat entry " + p.string() + ": " + ec.message();
				return false;
			}
			// M00-C (ASTRA-63): only skip the root regular manifest file; NEVER ignore a directory named _backup_manifest.json!
			if (EqualsIgnoreCase(rel, BACKUP_MANIFEST_NAME) && std::filesystem::is_regular_file(st)) {
				it.increment(ec);
				if (ec) {
					if (error_out) *error_out = "I/O error while enumerating " + cur.string() + ": " + ec.message();
					return false;
				}
				continue;
			}
			if (std::filesystem::is_directory(st)) {
				stack.push_back(p);
			} else if (std::filesystem::is_regular_file(st)) {
				const std::string lower_rel = ToLowerAscii(rel);
				if (!seen_lower.insert(lower_rel).second) {
					if (error_out) *error_out = "Duplicate/case-colliding file in save tree: " + rel;
					return false;
				}
				ManifestEntry me;
				me.rel_path = rel;
				if (!ComputeFileSha256(p, me.size, me.sha256, error_out)) {
					return false;
				}
				files_out.push_back(std::move(me));
			} else {
				if (error_out) *error_out = "Unsupported non-regular entry in save tree: " + p.string();
				return false;
			}
			it.increment(ec);
			if (ec) {
				if (error_out) *error_out = "I/O error while enumerating " + cur.string() + ": " + ec.message();
				return false;
			}
		}
	}
	std::sort(files_out.begin(), files_out.end(),
	          [](const ManifestEntry& a, const ManifestEntry& b) { return a.rel_path < b.rel_path; });
	return true;
}

// Unified save-tree classifier (M00-C + M00-A): Empty / Slots / SceneMemory / Mixed / Unknown / Error.
// Inspects relative paths from PPSA26344 root and enforces exact SceneMemory ABI constraints.
inline bool ClassifySaveTree(const std::filesystem::path& dir_path, TreeClassification& out,
                             Manifest* manifest_out = nullptr, std::string* error_out = nullptr) {
	out = {};
	std::vector<ManifestEntry> files;
	bool                       existed = false;
	std::string                inv_err;
	if (!InventoryRegularFilesStrict(dir_path, files, existed, &inv_err)) {
		out.kind   = SaveTreeKind::Error;
		out.detail = inv_err;
		if (error_out) *error_out = inv_err;
		return false;
	}
	if (!existed) {
		out.kind = SaveTreeKind::Missing;
		return true;
	}
	if (files.empty()) {
		// Check whether there are any empty unexpected subdirectories.
		std::error_code ec;
		auto            it = std::filesystem::directory_iterator(dir_path, ec);
		if (ec) {
			out.kind   = SaveTreeKind::Error;
			out.detail = "Failed to enumerate directory: " + ec.message();
			if (error_out) *error_out = out.detail;
			return false;
		}
		bool has_non_manifest_entry = false;
		for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
			if (ec) {
				out.kind   = SaveTreeKind::Error;
				out.detail = "I/O error while enumerating directory: " + ec.message();
				if (error_out) *error_out = out.detail;
				return false;
			}
			if (!EqualsIgnoreCase(it->path().filename().string(), BACKUP_MANIFEST_NAME)) {
				has_non_manifest_entry = true;
				break;
			}
		}
		if (has_non_manifest_entry) {
			out.kind   = SaveTreeKind::Unknown;
			out.detail = "Directory contains empty/unrecognized subdirectories without save files.";
			return true;
		}
		out.kind = SaveTreeKind::Empty;
		return true;
	}

	std::set<std::string> non_empty_slots;
	bool                  has_memory_dat = false;
	bool                  has_param_bin  = false;
	bool                  has_unknown    = false;
	std::string           unknown_reason;
	uint64_t              total_bytes = 0;

	for (const auto& f: files) {
		total_bytes += f.size;
		const auto slash = f.rel_path.find('/');
		const std::string_view top = (slash == std::string::npos) ? std::string_view(f.rel_path)
		                                                          : std::string_view(f.rel_path).substr(0, slash);
		if (IsSlotEntryName(top)) {
			if (f.size > 0) {
				non_empty_slots.insert(ToLowerAscii(top));
			}
			continue;
		}
		if (IsKeepMetadataName(top)) {
			const std::string lower = ToLowerAscii(f.rel_path);
			if (lower == "sce_sdmemory/1000/memory.dat") {
				if (has_memory_dat) {
					has_unknown    = true;
					unknown_reason = "Duplicate sce_sdmemory/1000/memory.dat";
					break;
				}
				if (f.size < MEMORY_DAT_MIN_BYTES || f.size > MEMORY_DAT_MAX_BYTES) {
					has_unknown    = true;
					unknown_reason = "sce_sdmemory/1000/memory.dat size out of range (" + std::to_string(f.size) + ")";
					break;
				}
				has_memory_dat = true;
				continue;
			}
			if (lower == "sce_sdmemory/1000/param.bin") {
				if (has_param_bin) {
					has_unknown    = true;
					unknown_reason = "Duplicate sce_sdmemory/1000/param.bin";
					break;
				}
				if (f.size != PARAM_BIN_EXACT_BYTES) {
					has_unknown    = true;
					unknown_reason = "sce_sdmemory/1000/param.bin size != 1328 (" + std::to_string(f.size) + ")";
					break;
				}
				has_param_bin = true;
				continue;
			}
			// Any other file inside sce_sdmemory: disallowed in pure SceneMemory; mark unknown.
			has_unknown    = true;
			unknown_reason = "Unexpected file inside sce_sdmemory: " + f.rel_path;
			break;
		}
		has_unknown    = true;
		unknown_reason = "Unrecognized file in save tree: " + f.rel_path;
		break;
	}

	out.file_count  = files.size();
	out.total_bytes = total_bytes;
	out.slot_count  = static_cast<int>(non_empty_slots.size());
	out.tree_sha256 = ComputeTreeSha256(files);

	const bool partial_sdmem = (has_memory_dat != has_param_bin);
	const bool valid_sdmem   = (has_memory_dat && has_param_bin);
	out.has_scene_memory     = valid_sdmem;

	if (has_unknown || partial_sdmem) {
		out.kind   = SaveTreeKind::Unknown;
		out.detail = has_unknown ? unknown_reason : "Incomplete sce_sdmemory/1000 pair (requires both memory.dat and param.bin).";
	} else if (out.slot_count > 0 && valid_sdmem) {
		out.kind = SaveTreeKind::Mixed;
	} else if (out.slot_count > 0) {
		out.kind = SaveTreeKind::Slots;
	} else if (valid_sdmem) {
		out.kind = SaveTreeKind::SceneMemory;
	} else {
		out.kind   = SaveTreeKind::Unknown;
		out.detail = "Directory contains only 0-byte slot files.";
	}

	if (manifest_out != nullptr) {
		manifest_out->format_version = 3;
		manifest_out->title_id       = std::string(TITLE_ID);
		manifest_out->tree_kind      = out.kind;
		manifest_out->slot_count     = out.slot_count;
		manifest_out->complete       = IsRecognizedNonEmptyKind(out.kind);
		manifest_out->tree_sha256    = out.tree_sha256;
		manifest_out->files          = std::move(files);
	}
	return true;
}

inline int CountValidSlotsInDir(const std::filesystem::path& dir_path) {
	TreeClassification tc;
	if (!ClassifySaveTree(dir_path, tc)) return 0;
	return tc.slot_count;
}

inline bool BuildDirectoryManifest(const std::filesystem::path& dir_path, Manifest& out, std::string* error_out) {
	TreeClassification tc;
	if (!ClassifySaveTree(dir_path, tc, &out, error_out)) {
		return false;
	}
	if (!IsRecognizedNonEmptyKind(tc.kind)) {
		if (error_out) {
			*error_out = "Save tree is not a recognized non-empty type (kind=" +
			             std::string(SaveTreeKindToString(tc.kind)) +
			             (tc.detail.empty() ? "" : (": " + tc.detail)) + ").";
		}
		return false;
	}
	return true;
}

// Resolves PPSA26344 save payload root inside an extracted zip or save folder for Slots, SceneMemory, and Mixed.
inline std::filesystem::path ResolveSavePayloadRoot(const std::filesystem::path& root_dir,
                                                    TreeClassification*          class_out = nullptr) {
	std::filesystem::path current = root_dir;
	for (int depth = 0; depth < 4; ++depth) {
		if (IsReparseOrSymlink(current)) return {};
		TreeClassification tc;
		if (ClassifySaveTree(current, tc) && IsRecognizedNonEmptyKind(tc.kind)) {
			if (class_out) *class_out = tc;
			return current;
		}
		std::error_code ec;
		if (!std::filesystem::exists(current, ec) || !std::filesystem::is_directory(current, ec)) return {};
		std::vector<std::filesystem::path> subdirs;
		std::filesystem::path              title_dir, save_root_dir;
		for (const auto& e: std::filesystem::directory_iterator(current, ec)) {
			if (ec) return {};
			if (IsReparseOrSymlink(e.path())) continue;
			const auto st = std::filesystem::symlink_status(e.path(), ec);
			if (ec || !std::filesystem::is_directory(st)) continue;
			const auto fname = e.path().filename().string();
			if (EqualsIgnoreCase(fname, TITLE_ID)) title_dir = e.path();
			else if (EqualsIgnoreCase(fname, SAVE_ROOT_NAME)) save_root_dir = e.path();
			subdirs.push_back(e.path());
		}
		if (!title_dir.empty()) current = title_dir;
		else if (!save_root_dir.empty()) current = save_root_dir;
		else if (subdirs.size() == 1) current = subdirs[0];
		else break;
	}
	return {};
}

inline std::string JsonEscape(std::string_view s) {
	std::string out;
	out.reserve(s.size() + 8);
	for (char c: s) {
		switch (c) {
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default: out.push_back(c); break;
		}
	}
	return out;
}

// Atomic replacement WITHOUT deleting the existing destination before rename (prevents crash window!).
inline bool WriteTextFileAtomic(const std::filesystem::path& path, const std::string& content, std::string* error_out) {
	if (HasReparseOnAnyAncestor(path.parent_path()) || IsReparseOrSymlink(path)) {
		if (error_out) *error_out = "Refused atomic write on symlink/junction path: " + path.string();
		return false;
	}
	const auto tmp = path.parent_path() / (path.filename().string() + ".tmp_" + UniqueTag());
	{
		std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
		if (!out) {
			if (error_out) *error_out = "Failed to open temp file for write: " + tmp.string();
			return false;
		}
		out.write(content.data(), static_cast<std::streamsize>(content.size()));
		out.flush();
		if (!out) {
			if (error_out) *error_out = "Failed to write/flush temp file: " + tmp.string();
			return false;
		}
	}
#if defined(_WIN32)
	if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
		std::error_code ec2;
		std::filesystem::remove(tmp, ec2);
		if (error_out) *error_out = "Failed to atomically replace file: " + path.string();
		return false;
	}
	return true;
#else
	std::error_code ec;
	std::filesystem::rename(tmp, path, ec); // POSIX rename() atomically replaces path without unlinking first!
	if (ec) {
		std::error_code ec2;
		std::filesystem::remove(tmp, ec2);
		if (error_out) *error_out = "Failed to atomically replace file: " + path.string() + " (" + ec.message() + ")";
		return false;
	}
	return true;
#endif
}

inline bool WriteManifestFile(const std::filesystem::path& dir_path, const Manifest& m, std::string* error_out) {
	std::ostringstream oss;
	oss << "{\n";
	oss << "  \"format_version\": 3,\n";
	oss << "  \"title_id\": \"" << JsonEscape(m.title_id) << "\",\n";
	oss << "  \"tree_kind\": \"" << SaveTreeKindToString(m.tree_kind) << "\",\n";
	oss << "  \"slot_count\": " << m.slot_count << ",\n";
	oss << "  \"complete\": " << (m.complete ? "true" : "false") << ",\n";
	oss << "  \"tree_sha256\": \"" << JsonEscape(m.tree_sha256) << "\",\n";
	oss << "  \"files\": [\n";
	for (size_t i = 0; i < m.files.size(); ++i) {
		const auto& f = m.files[i];
		oss << "    {\"path\": \"" << JsonEscape(f.rel_path) << "\", \"size\": " << f.size
		    << ", \"sha256\": \"" << JsonEscape(f.sha256) << "\"}" << (i + 1 < m.files.size() ? "," : "") << "\n";
	}
	oss << "  ]\n}\n";
	return WriteTextFileAtomic(dir_path / std::string(BACKUP_MANIFEST_NAME), oss.str(), error_out);
}

// Strict tokenizer helpers for JSON manifests and journals (replaces fragile substring scans).
inline void SkipWs(const std::string& s, size_t& pos) {
	while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) ++pos;
}

inline bool ParseJsonStringAt(const std::string& text, size_t& pos, std::string& out) {
	SkipWs(text, pos);
	if (pos >= text.size() || text[pos] != '"') return false;
	std::string res;
	for (size_t i = pos + 1; i < text.size(); ++i) {
		if (text[i] == '\\' && i + 1 < text.size()) {
			const char n = text[++i];
			if (n == '"' || n == '\\' || n == '/') res.push_back(n);
			else if (n == 'n') res.push_back('\n');
			else if (n == 'r') res.push_back('\r');
			else if (n == 't') res.push_back('\t');
			else return false;
		} else if (text[i] == '"') {
			out = std::move(res);
			pos = i + 1;
			return true;
		} else if (static_cast<unsigned char>(text[i]) < 32u) {
			return false;
		} else {
			res.push_back(text[i]);
		}
	}
	return false;
}

inline bool ParseJsonUint64At(const std::string& text, size_t& pos, uint64_t& out) {
	SkipWs(text, pos);
	if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') return false;
	uint64_t v = 0;
	while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
		const uint64_t digit = static_cast<uint64_t>(text[pos] - '0');
		if (v > (UINT64_MAX - digit) / 10u) return false;
		v = v * 10u + digit;
		++pos;
	}
	out = v;
	return true;
}

inline bool ParseJsonBoolAt(const std::string& text, size_t& pos, bool& out) {
	SkipWs(text, pos);
	if (text.compare(pos, 4, "true") == 0) { out = true; pos += 4; return true; }
	if (text.compare(pos, 5, "false") == 0) { out = false; pos += 5; return true; }
	return false;
}

inline bool IsHexSha256(std::string_view s) {
	if (s.size() != 64) return false;
	for (char c: s) {
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
	}
	return true;
}

inline bool ReadManifestFile(const std::filesystem::path& manifest_path, Manifest& out, bool& is_legacy_v1,
                             std::string* error_out) {
	out          = {};
	is_legacy_v1 = false;
	if (IsReparseOrSymlink(manifest_path)) {
		if (error_out) *error_out = "Refused symlink/junction manifest: " + manifest_path.string();
		return false;
	}
	std::ifstream in(manifest_path, std::ios::binary);
	if (!in) {
		if (error_out) *error_out = "Cannot read manifest: " + manifest_path.string();
		return false;
	}
	std::ostringstream ss;
	ss << in.rdbuf();
	const std::string text = ss.str();

	size_t pos = 0;
	SkipWs(text, pos);
	if (pos >= text.size() || text[pos] != '{') {
		if (error_out) *error_out = "Corrupt manifest (expected JSON object): " + manifest_path.string();
		return false;
	}
	++pos;

	bool saw_version = false, saw_title = false, saw_complete = false, saw_files = false, saw_kind = false;
	bool saw_tree_sha = false, saw_slot_count = false;
	std::set<std::string> seen_root_keys;
	std::set<std::string> seen_file_paths_lower;
	auto is_valid_manifest_rel_path = [](const std::string& p) {
		if (p.empty() || p.front() == '/' || p.back() == '/') return false;
		if (p.find('\\') != std::string::npos || p.find(':') != std::string::npos) return false;
		size_t start = 0;
		while (start < p.size()) {
			const size_t slash = p.find('/', start);
			const size_t len   = (slash == std::string::npos) ? (p.size() - start) : (slash - start);
			if (len == 0) return false;
			const std::string_view seg(p.data() + start, len);
			if (seg == "." || seg == "..") return false;
			if (slash == std::string::npos) break;
			start = slash + 1;
		}
		return true;
	};
	bool first_root_kv = true;
	while (true) {
		SkipWs(text, pos);
		if (pos >= text.size()) return false;
		if (text[pos] == '}') { ++pos; break; }
		if (!first_root_kv) {
			if (text[pos] != ',') return false;
			++pos;
			SkipWs(text, pos);
			if (pos >= text.size() || text[pos] == '}') return false; // reject trailing comma
		}
		first_root_kv = false;
		std::string key;
		if (!ParseJsonStringAt(text, pos, key)) {
			if (error_out) *error_out = "Corrupt manifest key.";
			return false;
		}
		if (!seen_root_keys.insert(key).second) {
			if (error_out) *error_out = "Duplicate key in manifest: " + key;
			return false;
		}
		SkipWs(text, pos);
		if (pos >= text.size() || text[pos] != ':') return false;
		++pos;

		if (key == "format_version") {
			uint64_t v = 0;
			if (!ParseJsonUint64At(text, pos, v) || v < 1 || v > 3) return false;
			out.format_version = static_cast<int>(v);
			saw_version        = true;
		} else if (key == "title_id") {
			if (!ParseJsonStringAt(text, pos, out.title_id)) return false;
			saw_title = true;
		} else if (key == "tree_kind") {
			std::string ks;
			if (!ParseJsonStringAt(text, pos, ks) || !ParseSaveTreeKind(ks, out.tree_kind)) return false;
			saw_kind = true;
		} else if (key == "slot_count") {
			uint64_t sc = 0;
			if (!ParseJsonUint64At(text, pos, sc) || sc > 100000u) return false;
			out.slot_count = static_cast<int>(sc);
			saw_slot_count = true;
		} else if (key == "complete") {
			if (!ParseJsonBoolAt(text, pos, out.complete)) return false;
			saw_complete = true;
		} else if (key == "tree_sha256") {
			if (!ParseJsonStringAt(text, pos, out.tree_sha256) || !IsHexSha256(out.tree_sha256)) return false;
			saw_tree_sha = true;
		} else if (key == "files") {
			SkipWs(text, pos);
			if (pos >= text.size() || text[pos] != '[') return false;
			++pos;
			saw_files = true;
			bool first_elem = true;
			while (true) {
				SkipWs(text, pos);
				if (pos >= text.size()) return false;
				if (text[pos] == ']') { ++pos; break; }
				if (!first_elem) {
					if (text[pos] != ',') return false;
					++pos;
					SkipWs(text, pos);
					if (pos >= text.size() || text[pos] == ']') return false;
				}
				first_elem = false;
				if (text[pos] != '{') return false;
				++pos;
				ManifestEntry         me;
				bool                  has_p = false, has_s = false, has_h = false;
				std::set<std::string> seen_fk;
				bool                  first_fkv = true;
				while (true) {
					SkipWs(text, pos);
					if (pos >= text.size()) return false;
					if (text[pos] == '}') { ++pos; break; }
					if (!first_fkv) {
						if (text[pos] != ',') return false;
						++pos;
						SkipWs(text, pos);
						if (pos >= text.size() || text[pos] == '}') return false;
					}
					first_fkv = false;
					std::string fk;
					if (!ParseJsonStringAt(text, pos, fk)) return false;
					if (!seen_fk.insert(fk).second) return false;
					SkipWs(text, pos);
					if (pos >= text.size() || text[pos] != ':') return false;
					++pos;
					if (fk == "path") {
						if (!ParseJsonStringAt(text, pos, me.rel_path) || !is_valid_manifest_rel_path(me.rel_path)) return false;
						has_p = true;
					} else if (fk == "size") {
						if (!ParseJsonUint64At(text, pos, me.size)) return false;
						has_s = true;
					} else if (fk == "sha256") {
						if (!ParseJsonStringAt(text, pos, me.sha256) || !IsHexSha256(me.sha256)) return false;
						has_h = true;
					} else {
						return false;
					}
				}
				if (!has_p || !has_s || !has_h) return false;
				if (!seen_file_paths_lower.insert(ToLowerAscii(me.rel_path)).second) {
					if (error_out) *error_out = "Duplicate file path in manifest: " + me.rel_path;
					return false;
				}
				out.files.push_back(std::move(me));
			}
		} else {
			if (error_out) *error_out = "Unknown key in manifest: " + key;
			return false;
		}
	}
	SkipWs(text, pos);
	if (pos != text.size()) {
		if (error_out) *error_out = "Trailing garbage in manifest.";
		return false;
	}
	if (!saw_complete || !out.complete) {
		if (error_out) *error_out = "Manifest is not marked complete=true.";
		return false;
	}
	if (saw_title && !EqualsIgnoreCase(out.title_id, TITLE_ID)) {
		if (error_out) *error_out = "Manifest title_id mismatch: " + out.title_id;
		return false;
	}
	if (!saw_version) out.format_version = saw_files ? 2 : 1;
	if (out.format_version == 1) {
		if (saw_files) return false;
		is_legacy_v1 = true;
		return true;
	}
	// v2 and v3 MUST have a non-empty files array! (Closes ASTRA-63 P1: missing files cannot masquerade as legacy.)
	if (!saw_files || out.files.empty()) {
		if (error_out) *error_out = "Manifest v2/v3 missing required files list.";
		return false;
	}
	std::sort(out.files.begin(), out.files.end(),
	          [](const ManifestEntry& a, const ManifestEntry& b) { return a.rel_path < b.rel_path; });
	if (out.format_version >= 3) {
		if (!saw_title || !saw_slot_count || !saw_kind || !IsRecognizedNonEmptyKind(out.tree_kind) || !saw_tree_sha) {
			if (error_out) *error_out = "Manifest v3 missing required fields (title_id/slot_count/tree_kind/tree_sha256).";
			return false;
		}
		if (ComputeTreeSha256(out.files) != out.tree_sha256) {
			if (error_out) *error_out = "Manifest v3 internal tree_sha256 mismatch.";
			return false;
		}
	} else {
		out.tree_sha256 = ComputeTreeSha256(out.files);
	}
	return true;
}

inline bool ManifestsEqual(const Manifest& a, const Manifest& b, std::string* error_out) {
	if (a.files.size() != b.files.size()) {
		if (error_out) {
			*error_out = "File count mismatch (" + std::to_string(a.files.size()) + " vs " +
			             std::to_string(b.files.size()) + ").";
		}
		return false;
	}
	for (size_t i = 0; i < a.files.size(); ++i) {
		if (a.files[i].rel_path != b.files[i].rel_path || a.files[i].size != b.files[i].size ||
		    a.files[i].sha256 != b.files[i].sha256) {
			if (error_out) *error_out = "SHA-256/size mismatch for " + a.files[i].rel_path;
			return false;
		}
	}
	return true;
}

enum class BackupDirStatus { Missing, Valid, Disputed };

inline BackupDirStatus VerifyBackupDir(const std::filesystem::path& backup_dir, bool allow_legacy_no_manifest,
                                       std::string* reason_out = nullptr, Manifest* actual_out = nullptr) {
	std::error_code ec;
	const auto st = std::filesystem::symlink_status(backup_dir, ec);
	if (ec) {
		if (ec == std::errc::no_such_file_or_directory) return BackupDirStatus::Missing;
		if (reason_out) *reason_out = "Failed to stat backup dir: " + ec.message();
		return BackupDirStatus::Disputed;
	}
	if (st.type() == std::filesystem::file_type::not_found) {
		return BackupDirStatus::Missing;
	}
	if (IsReparseOrSymlink(backup_dir) || !std::filesystem::is_directory(st)) {
		if (reason_out) *reason_out = "Backup path is not a regular directory or is a symlink/junction.";
		return BackupDirStatus::Disputed;
	}
	const auto manifest_path = backup_dir / std::string(BACKUP_MANIFEST_NAME);
	const bool has_manifest  = std::filesystem::exists(manifest_path, ec);
	if (ec) {
		if (reason_out) *reason_out = "Failed to stat manifest: " + ec.message();
		return BackupDirStatus::Disputed;
	}

	Manifest    actual;
	std::string err;
	if (!BuildDirectoryManifest(backup_dir, actual, &err)) {
		if (reason_out) *reason_out = err;
		return BackupDirStatus::Disputed;
	}

	if (has_manifest) {
		Manifest stored;
		bool     is_legacy_v1 = false;
		if (!ReadManifestFile(manifest_path, stored, is_legacy_v1, &err)) {
			if (reason_out) *reason_out = err;
			return BackupDirStatus::Disputed;
		}
		if (!is_legacy_v1) {
			if (!ManifestsEqual(stored, actual, &err)) {
				if (reason_out) *reason_out = "Backup manifest verification failed: " + err;
				return BackupDirStatus::Disputed;
			}
			if (stored.format_version >= 3 && stored.tree_kind != actual.tree_kind) {
				if (reason_out) *reason_out = "Backup manifest tree_kind mismatch.";
				return BackupDirStatus::Disputed;
			}
		} else if (!allow_legacy_no_manifest) {
			if (reason_out) *reason_out = "Legacy v1 manifest not accepted for this backup.";
			return BackupDirStatus::Disputed;
		}
		if (actual_out) *actual_out = std::move(actual);
		return BackupDirStatus::Valid;
	}

	if (!allow_legacy_no_manifest) {
		if (reason_out) *reason_out = "Backup manifest missing.";
		return BackupDirStatus::Disputed;
	}
	if (actual_out) *actual_out = std::move(actual);
	return BackupDirStatus::Valid;
}

inline bool RemoveEntrySafe(const std::filesystem::path& entry_path, const std::filesystem::path& allowed_root,
                            std::string* error_out) {
	if (!IsPathStrictlyInside(allowed_root, entry_path)) {
		if (error_out) *error_out = "Refused to remove path outside allowed root: " + entry_path.string();
		return false;
	}
	if (HasReparseOnAnyAncestor(allowed_root)) {
		if (error_out) *error_out = "Refused removal: allowed root has symlink/junction ancestor.";
		return false;
	}
	std::error_code ec;
	const auto st = std::filesystem::symlink_status(entry_path, ec);
	if (ec == std::errc::no_such_file_or_directory || st.type() == std::filesystem::file_type::not_found) {
		return true;
	}
	if (ec) {
		if (error_out) *error_out = "Failed to stat path for removal: " + ec.message();
		return false;
	}
	if (IsReparseOrSymlink(entry_path)) {
		if (!std::filesystem::remove(entry_path, ec)) {
			if (error_out) *error_out = "Failed to remove symlink/junction: " + entry_path.string();
			return false;
		}
		return true;
	}
	std::filesystem::remove_all(entry_path, ec);
	if (ec) {
		if (error_out) *error_out = "Failed to remove path: " + entry_path.string() + " (" + ec.message() + ")";
		return false;
	}
	return true;
}

// Copies src_dir -> dst_dir strictly creating dst_dir EXCLUSIVELY (never reusing an existing staging dir),
// rejecting any symlink/junction, then verifying full SHA-256 manifest match.
inline bool CopyAndVerifyDirectoryExclusive(const std::filesystem::path& src_dir,
                                            const std::filesystem::path& dst_dir,
                                            const std::filesystem::path& dst_allowed_root,
                                            Manifest*                    verified_manifest_out,
                                            std::string*                 error_out,
                                            const FaultHooks*            hooks = nullptr) {
	if (!IsPathStrictlyInside(dst_allowed_root, dst_dir)) {
		if (error_out) *error_out = "Refused to write destination outside allowed root: " + dst_dir.string();
		return false;
	}
	if (HasReparseOnAnyAncestor(src_dir) || HasReparseOnPathWithin(dst_allowed_root, dst_dir)) {
		if (error_out) *error_out = "Refused symlink/junction on source or destination path.";
		return false;
	}
	Manifest src_manifest;
	if (!BuildDirectoryManifest(src_dir, src_manifest, error_out)) {
		return false;
	}
	std::error_code ec;
	std::filesystem::create_directories(dst_dir.parent_path(), ec);
	if (ec) {
		if (error_out) *error_out = "Failed to create parent dir: " + dst_dir.parent_path().string();
		return false;
	}
	// Exclusive directory creation: NEVER overwrite or adopt a pre-existing directory with the same name!
	if (!std::filesystem::create_directory(dst_dir, ec) || ec) {
		if (error_out) {
			*error_out = "Failed to exclusively create staging/destination directory " + dst_dir.string() +
			             (ec ? (" (" + ec.message() + ")") : " (already exists)");
		}
		return false;
	}

	for (const auto& entry: src_manifest.files) {
		const auto src_file = src_dir / entry.rel_path;
		const auto dst_file = dst_dir / entry.rel_path;
		if (!IsPathStrictlyInside(dst_allowed_root, dst_file)) {
			if (error_out) *error_out = "Unsafe destination file path: " + dst_file.string();
			return false;
		}
		if (hooks && hooks->fail_copy_file && hooks->fail_copy_file(src_file)) {
			if (error_out) *error_out = "Injected copy failure on: " + entry.rel_path;
			return false;
		}
		std::filesystem::create_directories(dst_file.parent_path(), ec);
		if (ec) {
			if (error_out) *error_out = "Failed to create parent dir for: " + dst_file.string();
			return false;
		}
		std::filesystem::copy_file(src_file, dst_file, std::filesystem::copy_options::none, ec);
		if (ec) {
			if (error_out) *error_out = "Failed to copy file: " + entry.rel_path + " (" + ec.message() + ")";
			return false;
		}
	}
	Manifest dst_manifest;
	if (!BuildDirectoryManifest(dst_dir, dst_manifest, error_out)) {
		return false;
	}
	if (!ManifestsEqual(src_manifest, dst_manifest, error_out)) {
		return false;
	}
	if (verified_manifest_out != nullptr) {
		*verified_manifest_out = std::move(dst_manifest);
	}
	return true;
}

struct TxnJournal {
	int         format_version = 2;
	std::string txn_id;
	std::string stage;
	std::string target_dir;
	std::string staging_dir;
	std::string prev_dir;
	std::string expected_target_sha256;
	std::string expected_prev_sha256;
};

inline bool WriteTxnJournal(const std::filesystem::path& journal_path, const TxnJournal& j, std::string* error_out,
                            const FaultHooks* hooks = nullptr) {
	if (hooks && hooks->fail_write_journal_stage && hooks->fail_write_journal_stage(j.stage)) {
		if (error_out) *error_out = "Injected journal write failure at stage=" + j.stage;
		return false;
	}
	std::ostringstream oss;
	oss << "{\n"
	    << "  \"format_version\": 2,\n"
	    << "  \"txn_id\": \"" << JsonEscape(j.txn_id) << "\",\n"
	    << "  \"stage\": \"" << JsonEscape(j.stage) << "\",\n"
	    << "  \"target_dir\": \"" << JsonEscape(j.target_dir) << "\",\n"
	    << "  \"staging_dir\": \"" << JsonEscape(j.staging_dir) << "\",\n"
	    << "  \"prev_dir\": \"" << JsonEscape(j.prev_dir) << "\",\n"
	    << "  \"expected_target_sha256\": \"" << JsonEscape(j.expected_target_sha256) << "\",\n"
	    << "  \"expected_prev_sha256\": \"" << JsonEscape(j.expected_prev_sha256) << "\"\n"
	    << "}\n";
	return WriteTextFileAtomic(journal_path, oss.str(), error_out);
}

inline bool ReadTxnJournal(const std::filesystem::path& journal_path, TxnJournal& out, std::string* error_out) {
	out = {};
	if (IsReparseOrSymlink(journal_path)) {
		if (error_out) *error_out = "Refused symlink/junction journal: " + journal_path.string();
		return false;
	}
	std::ifstream in(journal_path, std::ios::binary);
	if (!in) {
		if (error_out) *error_out = "Failed to open journal: " + journal_path.string();
		return false;
	}
	std::ostringstream ss;
	ss << in.rdbuf();
	const std::string text = ss.str();

	size_t pos = 0;
	SkipWs(text, pos);
	if (pos >= text.size() || text[pos] != '{') return false;
	++pos;
	std::set<std::string> seen_jkeys;
	bool                  saw_version = false;
	bool                  first_jkv   = true;
	while (true) {
		SkipWs(text, pos);
		if (pos >= text.size()) return false;
		if (text[pos] == '}') { ++pos; break; }
		if (!first_jkv) {
			if (text[pos] != ',') return false;
			++pos;
			SkipWs(text, pos);
			if (pos >= text.size() || text[pos] == '}') return false;
		}
		first_jkv = false;
		std::string key;
		if (!ParseJsonStringAt(text, pos, key)) return false;
		if (!seen_jkeys.insert(key).second) return false;
		SkipWs(text, pos);
		if (pos >= text.size() || text[pos] != ':') return false;
		++pos;
		if (key == "format_version") {
			uint64_t v = 0;
			if (!ParseJsonUint64At(text, pos, v) || v != 2) return false;
			out.format_version = static_cast<int>(v);
			saw_version        = true;
		} else if (key == "txn_id") { if (!ParseJsonStringAt(text, pos, out.txn_id)) return false; }
		else if (key == "stage") { if (!ParseJsonStringAt(text, pos, out.stage)) return false; }
		else if (key == "target_dir") { if (!ParseJsonStringAt(text, pos, out.target_dir)) return false; }
		else if (key == "staging_dir") { if (!ParseJsonStringAt(text, pos, out.staging_dir)) return false; }
		else if (key == "prev_dir") { if (!ParseJsonStringAt(text, pos, out.prev_dir)) return false; }
		else if (key == "expected_target_sha256") { if (!ParseJsonStringAt(text, pos, out.expected_target_sha256)) return false; }
		else if (key == "expected_prev_sha256") { if (!ParseJsonStringAt(text, pos, out.expected_prev_sha256)) return false; }
		else { return false; }
	}
	SkipWs(text, pos);
	if (pos != text.size()) return false;
	// M00-B (ASTRA-63): require format_version==2, non-empty txn_id, valid target SHA, and valid prev SHA whenever prev_dir is set.
	if (!saw_version || out.format_version != 2 || out.txn_id.empty() ||
	    out.stage.empty() || out.target_dir.empty() || out.staging_dir.empty()) {
		return false;
	}
	if (!IsHexSha256(out.expected_target_sha256)) return false;
	if (!out.prev_dir.empty() && !IsHexSha256(out.expected_prev_sha256)) return false;
	return true;
}

inline bool StatExistsStrict(const std::filesystem::path& p, bool& exists_out, std::string* error_out) {
	std::error_code ec;
	const auto      st = std::filesystem::symlink_status(p, ec);
	if (ec) {
		if (ec == std::errc::no_such_file_or_directory) {
			exists_out = false;
			return true;
		}
		if (error_out) *error_out = "Failed to stat " + p.string() + ": " + ec.message();
		return false;
	}
	exists_out = (st.type() != std::filesystem::file_type::not_found);
	return true;
}

// Recovers interrupted transactions ONLY under an already-held ScopedProcessLock (M00-B).
// Verifies all paths are direct distinct children of parent_root with no reparse points,
// checks staging/prev ownership by txn_id, fails closed on stat/cleanup errors,
// and resolves by actual SHA-256 content; on ANY ambiguity preserves BOTH copies intact.
inline bool RecoverPendingTransactionsLocked(const ScopedProcessLock& lock, const std::filesystem::path& parent_root,
                                             std::string* message_out, std::string* error_out) {
	if (!lock.IsLocked()) {
		if (error_out) *error_out = "Internal error: recovery called without holding process lock.";
		return false;
	}
	if (HasReparseOnAnyAncestor(parent_root)) {
		if (error_out) *error_out = "Refused recovery: symlink/junction on path " + parent_root.string();
		return false;
	}
	bool root_exists = false;
	if (!StatExistsStrict(parent_root, root_exists, error_out)) return false;
	if (!root_exists) return true;

	std::error_code ec;
	const auto journal_path   = parent_root / std::string(TXN_STATE_NAME);
	bool       journal_exists = false;
	if (!StatExistsStrict(journal_path, journal_exists, error_out)) return false;
	if (journal_exists || IsReparseOrSymlink(journal_path)) {
		TxnJournal  j;
		std::string jerr;
		if (!ReadTxnJournal(journal_path, j, &jerr)) {
			if (error_out) {
				*error_out = "Corrupt or incomplete transaction journal at " + journal_path.string() +
				             "; preserving all directories for manual inspection.";
			}
			return false;
		}
		const std::filesystem::path target(j.target_dir);
		const std::filesystem::path staging(j.staging_dir);
		const std::filesystem::path prev(j.prev_dir);

		// Verify all journal paths are distinct direct children of parent_root, owned by this txn_id, and not symlinks!
		const std::string target_base       = target.filename().string();
		const std::string expected_staging  = target_base + ".__staging_" + j.txn_id + "__";
		const std::string expected_prev     = target_base + ".__prev_" + j.txn_id + "__";
		const bool        staging_owned     = EqualsIgnoreCase(staging.filename().string(), expected_staging);
		const bool        prev_owned        = j.prev_dir.empty() || EqualsIgnoreCase(prev.filename().string(), expected_prev);
		if (!IsDirectChildOf(parent_root, target) || !IsDirectChildOf(parent_root, staging) || !staging_owned || !prev_owned ||
		    (!j.prev_dir.empty() && !IsDirectChildOf(parent_root, prev)) ||
		    PathsOverlap(target, staging) || (!j.prev_dir.empty() && (PathsOverlap(target, prev) || PathsOverlap(staging, prev))) ||
		    IsReparseOrSymlink(target) || IsReparseOrSymlink(staging) || (!j.prev_dir.empty() && IsReparseOrSymlink(prev))) {
			if (error_out) {
				*error_out = "Journal paths failed ownership/containment/uniqueness/reparse validation at " +
				             journal_path.string() + "; preserving all directories.";
			}
			return false;
		}

		bool has_target = false, has_prev = false, has_staging = false;
		if (!StatExistsStrict(target, has_target, error_out) ||
		    !StatExistsStrict(staging, has_staging, error_out) ||
		    (!j.prev_dir.empty() && !StatExistsStrict(prev, has_prev, error_out))) {
			return false;
		}

		auto matches_sha = [](const std::filesystem::path& dir, const std::string& expected_sha) {
			if (!IsHexSha256(expected_sha)) return false;
			TreeClassification tc;
			return ClassifySaveTree(dir, tc) && IsRecognizedNonEmptyKind(tc.kind) && tc.tree_sha256 == expected_sha;
		};
		auto remove_journal_strict = [&]() -> bool {
			std::error_code jec;
			const bool      removed = std::filesystem::remove(journal_path, jec);
			if (jec || !removed) {
				if (error_out) {
					*error_out = "Failed to remove transaction journal " + journal_path.string() +
					             (jec ? (": " + jec.message()) : "");
				}
				return false;
			}
			return true;
		};

		if (j.stage == "moved_active_to_prev") {
			if (!has_target && has_prev && matches_sha(prev, j.expected_prev_sha256)) {
				std::filesystem::rename(prev, target, ec);
				if (ec) {
					if (error_out) {
						*error_out = "Recovery failed to restore " + prev.string() + " -> " + target.string() +
						             "; both copies preserved.";
					}
					return false;
				}
				if (has_staging) {
					std::string rm_err;
					if (!RemoveEntrySafe(staging, parent_root, &rm_err)) {
						if (error_out) *error_out = "Restored previous dir, but failed to clean staging: " + rm_err;
						return false;
					}
				}
				if (!remove_journal_strict()) return false;
				if (message_out) *message_out = "Recovered interrupted swap by restoring verified previous directory.";
				return true;
			}
			if (error_out) {
				*error_out = "Ambiguous interrupted swap (stage=moved_active_to_prev); preserving all copies in " +
				             parent_root.string() + " (target=" + target.string() + ", prev=" + prev.string() + ").";
			}
			return false;
		}

		if (j.stage == "prepared") {
			// Prepared covers both first creation (prev_dir empty, target missing) and replacement (target exists, prev missing).
			const bool target_ok =
			    (j.prev_dir.empty() && !has_target) ||
			    (!j.prev_dir.empty() && has_target && matches_sha(target, j.expected_prev_sha256));
			if (target_ok && !has_prev) {
				if (has_staging) {
					std::string rm_err;
					if (!RemoveEntrySafe(staging, parent_root, &rm_err)) {
						if (error_out) *error_out = "Failed to clean aborted staging directory: " + rm_err;
						return false;
					}
				}
				if (!remove_journal_strict()) return false;
				if (message_out) *message_out = "Cleaned up aborted staging directory from interrupted prepare stage.";
				return true;
			}
			if (error_out) {
				*error_out = "Ambiguous interrupted transaction (stage=prepared); preserving all copies in " +
				             parent_root.string();
			}
			return false;
		}

		if (j.stage == "activated_staging") {
			if (has_target && !has_prev && matches_sha(target, j.expected_target_sha256)) {
				if (has_staging) {
					std::string rm_err;
					if (!RemoveEntrySafe(staging, parent_root, &rm_err)) {
						if (error_out) *error_out = "Activated target verified, but failed to clean staging: " + rm_err;
						return false;
					}
				}
				return remove_journal_strict();
			}
			if (!has_target && has_prev && matches_sha(prev, j.expected_prev_sha256)) {
				std::filesystem::rename(prev, target, ec);
				if (ec) {
					if (error_out) *error_out = "Recovery failed to restore prev; preserving all copies.";
					return false;
				}
				return remove_journal_strict();
			}
			// Both target and prev exist (or SHA mismatch): NEVER delete either automatically!
			if (error_out) {
				*error_out = "Ambiguous interrupted activation (stage=activated_staging): preserving BOTH copies "
				             "target=" + target.string() + " prev=" + prev.string() + ".";
			}
			return false;
		}

		if (error_out) *error_out = "Unknown transaction journal stage '" + j.stage + "'; preserving all copies.";
		return false;
	}

	// Refuse silently proceeding if any orphaned .__prev_ exists (could be the sole old copy).
	ec.clear();
	for (std::filesystem::directory_iterator it(parent_root, ec); !ec && it != std::filesystem::directory_iterator();
	     it.increment(ec)) {
		const auto fname = it->path().filename().string();
		if (ContainsIgnoreCase(fname, ".__prev_")) {
			if (error_out) {
				*error_out = "Found orphaned previous-version directory (" + it->path().string() +
				             "); refusing to proceed automatically.";
			}
			return false;
		}
	}
	if (ec) {
		if (error_out) *error_out = "I/O error scanning for orphaned transactions in " + parent_root.string();
		return false;
	}
	return true;
}

enum class TargetExpectation : uint8_t {
	AnyRecognizedOrMissing = 0, // internal replacements where prior state was already backed up under the same lock
	MustBeMissing          = 1, // M00-A: UI saw no existing profile -> refuse if another process created it first
	MustMatchSha256        = 2, // M00-A: UI confirmed overwrite of exact tree_sha256 (or verified active before swap)
};

// Atomically replaces target_dir (inside allowed_root) with verified copy of src_payload_dir,
// strictly under an already-held ScopedProcessLock.
// Refuses overwriting an existing regular file or Unknown/Error tree; distinguishes Missing vs Exact(SHA) under lock.
inline bool ReplaceDirTransactionalLocked(const ScopedProcessLock&     lock,
                                          const std::filesystem::path& src_payload_dir,
                                          const std::filesystem::path& target_dir,
                                          const std::filesystem::path& allowed_root,
                                          bool                         write_manifest_in_target,
                                          bool                         keep_prev_on_success,
                                          const std::string&           expected_existing_sha256,
                                          std::string*                 error_out,
                                          const FaultHooks*            hooks = nullptr,
                                          TargetExpectation            expectation = TargetExpectation::AnyRecognizedOrMissing) {
	if (!lock.IsLocked()) {
		if (error_out) *error_out = "Internal error: ReplaceDirTransactionalLocked called without lock.";
		return false;
	}
	if (!IsDirectChildOf(allowed_root, target_dir)) {
		if (error_out) *error_out = "Target path is not a direct child of allowed root: " + target_dir.string();
		return false;
	}
	if (PathsOverlap(src_payload_dir, target_dir)) {
		if (error_out) *error_out = "Source and target paths overlap.";
		return false;
	}
	if (HasReparseOnAnyAncestor(src_payload_dir) || HasReparseOnPathWithin(allowed_root, target_dir)) {
		if (error_out) *error_out = "Refused symlink/junction on source or target path.";
		return false;
	}
	TreeClassification src_tc;
	if (!ClassifySaveTree(src_payload_dir, src_tc, nullptr, error_out) || !IsRecognizedNonEmptyKind(src_tc.kind)) {
		if (error_out && error_out->empty()) {
			*error_out = "Source is not a recognized save tree (kind=" +
			             std::string(SaveTreeKindToString(src_tc.kind)) +
			             (src_tc.detail.empty() ? "" : (": " + src_tc.detail)) + ").";
		}
		return false;
	}

	std::error_code ec;
	std::filesystem::create_directories(allowed_root, ec);
	if (ec) {
		if (error_out) *error_out = "Failed to create directory: " + allowed_root.string();
		return false;
	}
	const auto parent_dir = target_dir.parent_path();
	if (!RecoverPendingTransactionsLocked(lock, parent_dir, nullptr, error_out)) {
		return false;
	}

	// Strictly inspect existing target_dir under lock: reject regular files, symlinks, Unknown, Error, or TOCTOU mismatch!
	std::string existing_sha;
	bool        had_active = false;
	const auto  target_st  = std::filesystem::symlink_status(target_dir, ec);
	if (ec && ec != std::errc::no_such_file_or_directory) {
		if (error_out) *error_out = "Failed to stat target path " + target_dir.string() + ": " + ec.message();
		return false;
	}
	if (!ec && target_st.type() != std::filesystem::file_type::not_found) {
		if (expectation == TargetExpectation::MustBeMissing) {
			if (error_out) {
				*error_out = "Target profile already exists on disk (created concurrently); refusing unconfirmed overwrite: " +
				             target_dir.string();
			}
			return false;
		}
		if (IsReparseOrSymlink(target_dir) || !std::filesystem::is_directory(target_st)) {
			if (error_out) *error_out = "Refused to overwrite non-directory / file / symlink at " + target_dir.string();
			return false;
		}
		TreeClassification cur_tc;
		if (!ClassifySaveTree(target_dir, cur_tc, nullptr, error_out)) {
			return false;
		}
		if (cur_tc.kind == SaveTreeKind::Unknown || cur_tc.kind == SaveTreeKind::Error) {
			if (error_out) {
				*error_out = "Refused to overwrite unrecognized/unknown directory at " + target_dir.string() +
				             (cur_tc.detail.empty() ? "" : (" (" + cur_tc.detail + ")"));
			}
			return false;
		}
		if (expectation == TargetExpectation::MustMatchSha256) {
			if (!IsHexSha256(expected_existing_sha256) || cur_tc.tree_sha256 != expected_existing_sha256) {
				if (error_out) {
					*error_out = "Target profile changed on disk since confirmation; aborting overwrite (" +
					             target_dir.string() + ").";
				}
				return false;
			}
		} else if (!expected_existing_sha256.empty() && cur_tc.tree_sha256 != expected_existing_sha256) {
			if (error_out) {
				*error_out = "Target profile changed on disk since confirmation; aborting overwrite (" +
				             target_dir.string() + ").";
			}
			return false;
		}
		existing_sha = cur_tc.tree_sha256;
		had_active   = true;
	} else if (expectation == TargetExpectation::MustMatchSha256 || !expected_existing_sha256.empty()) {
		if (error_out) *error_out = "Expected existing target disappeared before lock: " + target_dir.string();
		return false;
	}

	const std::string tag       = UniqueTag();
	const std::string base_name = target_dir.filename().string();
	const auto        staging   = parent_dir / (base_name + ".__staging_" + tag + "__");
	const auto        prev      = parent_dir / (base_name + ".__prev_" + tag + "__");
	const auto        journal   = parent_dir / std::string(TXN_STATE_NAME);

	Manifest staged_manifest;
	if (!CopyAndVerifyDirectoryExclusive(src_payload_dir, staging, allowed_root, &staged_manifest, error_out, hooks)) {
		// Only remove staging if it was actually created by us (ignore if exclusive create failed on collision).
		if (std::filesystem::exists(staging, ec) && !IsReparseOrSymlink(staging)) {
			// Check ownership: only remove when exclusive create succeeded (error message doesn't say already exists).
			if (!error_out || error_out->find("already exists") == std::string::npos) {
				(void)RemoveEntrySafe(staging, allowed_root, nullptr);
			}
		}
		return false;
	}
	if (write_manifest_in_target) {
		if (!WriteManifestFile(staging, staged_manifest, error_out)) {
			(void)RemoveEntrySafe(staging, allowed_root, nullptr);
			return false;
		}
	}

	TxnJournal tj;
	tj.txn_id                 = tag;
	tj.stage                  = "prepared";
	tj.target_dir             = target_dir.string();
	tj.staging_dir            = staging.string();
	tj.prev_dir               = had_active ? prev.string() : "";
	tj.expected_target_sha256 = staged_manifest.tree_sha256;
	tj.expected_prev_sha256   = existing_sha;

	if (!WriteTxnJournal(journal, tj, error_out, hooks)) {
		(void)RemoveEntrySafe(staging, allowed_root, nullptr);
		return false;
	}

	if (had_active) {
		std::filesystem::rename(target_dir, prev, ec);
		if (ec) {
			(void)RemoveEntrySafe(staging, allowed_root, nullptr);
			std::error_code jec;
			std::filesystem::remove(journal, jec);
			if (error_out) *error_out = "Failed to move existing directory aside: " + target_dir.string();
			return false;
		}
		tj.stage = "moved_active_to_prev";
		if (!WriteTxnJournal(journal, tj, error_out, hooks)) {
			// Attempt immediate rollback so disk is not left without active!
			std::error_code rec;
			std::filesystem::rename(prev, target_dir, rec);
			if (!rec) {
				(void)RemoveEntrySafe(staging, allowed_root, nullptr);
				std::error_code jec;
				std::filesystem::remove(journal, jec);
			}
			return false;
		}
		if (hooks && hooks->fail_after_rename_active_to_prev && hooks->fail_after_rename_active_to_prev()) {
			if (error_out) *error_out = "Injected crash/interruption after rename(active -> prev).";
			return false;
		}
	}

	bool rename_ok = false;
	if (hooks && hooks->fail_rename_staging_to_active && hooks->fail_rename_staging_to_active()) {
		rename_ok = false;
	} else {
		std::filesystem::rename(staging, target_dir, ec);
		rename_ok = !ec;
	}

	if (!rename_ok) {
		bool rollback_ok = true;
		if (had_active) {
			if (hooks && hooks->fail_rollback_rename && hooks->fail_rollback_rename()) {
				rollback_ok = false;
			} else {
				std::error_code rec;
				std::filesystem::rename(prev, target_dir, rec);
				rollback_ok = !rec;
				if (rollback_ok && !existing_sha.empty()) {
					TreeClassification check_tc;
					rollback_ok = ClassifySaveTree(target_dir, check_tc) && check_tc.tree_sha256 == existing_sha;
				}
			}
		}
		if (rollback_ok) {
			(void)RemoveEntrySafe(staging, allowed_root, nullptr);
			std::error_code jec;
			std::filesystem::remove(journal, jec);
			if (error_out) *error_out = "Failed to activate staged directory; previous directory was verified restored.";
		} else {
			if (error_out) {
				*error_out = "CRITICAL: Failed to activate staged directory AND rollback failed. "
				             "Both copies preserved at: prev=" + prev.string() + " staging=" + staging.string();
			}
		}
		return false;
	}

	tj.stage = "activated_staging";
	if (!WriteTxnJournal(journal, tj, error_out, hooks)) {
		// Target is already activated; keep prev intact and report paths instead of deleting prev!
		if (error_out) {
			*error_out += " (Preserving both target=" + target_dir.string() + " and prev=" + prev.string() + ")";
		}
		return false;
	}

	Manifest post_manifest;
	const bool post_ok = !(hooks && hooks->fail_post_verify && hooks->fail_post_verify()) &&
	                     BuildDirectoryManifest(target_dir, post_manifest, error_out) &&
	                     ManifestsEqual(staged_manifest, post_manifest, error_out);
	if (!post_ok) {
		if (error_out) {
			*error_out = "Post-activation verification failed" +
			             (error_out->empty() ? "" : (" (" + *error_out + ")")) +
			             "; previous copy preserved at " + prev.string();
		}
		return false;
	}

	if (had_active && !keep_prev_on_success) {
		std::string rm_err;
		if (!RemoveEntrySafe(prev, allowed_root, &rm_err)) {
			// Do NOT silently ignore removal error; leave journal/state visible!
			if (error_out) *error_out = "Activated new tree, but failed to clean up previous copy (" + rm_err + ").";
			return false;
		}
	}
	std::error_code jec;
	const bool      j_removed = std::filesystem::remove(journal, jec);
	if (jec || !j_removed) {
		if (error_out) {
			*error_out = "Activated new tree, but failed to clean up transaction journal (" +
			             (jec ? jec.message() : std::string("not removed")) + ").";
		}
		return false;
	}
	return true;
}

inline bool EnsureOriginalBackupLocked(const ScopedProcessLock&     lock,
                                       const std::filesystem::path& save_game_dir,
                                       const std::filesystem::path& profiles_root,
                                       std::string*                 error_out,
                                       const FaultHooks*            hooks = nullptr) {
	if (!lock.IsLocked()) {
		if (error_out) *error_out = "Internal error: EnsureOriginalBackupLocked called without lock.";
		return false;
	}
	const auto  orig_dir = profiles_root / std::string(BACKUP_ORIGINAL_NAME);
	std::string reason;
	const auto  st = VerifyBackupDir(orig_dir, true, &reason);
	if (st == BackupDirStatus::Valid) return true;
	if (st == BackupDirStatus::Disputed) {
		if (error_out) {
			*error_out = "Existing _backup_original failed verification (" + reason +
			             "); refusing to overwrite or delete it automatically.";
		}
		return false;
	}

	TreeClassification cur_tc;
	if (!ClassifySaveTree(save_game_dir, cur_tc, nullptr, error_out)) return false;
	if (cur_tc.kind == SaveTreeKind::Missing || cur_tc.kind == SaveTreeKind::Empty) return true;
	if (!IsRecognizedNonEmptyKind(cur_tc.kind)) {
		if (error_out) {
			*error_out = "Active _SaveData/PPSA26344 has unrecognized contents (" + cur_tc.detail +
			             "); refusing to proceed.";
		}
		return false;
	}
	return ReplaceDirTransactionalLocked(lock, save_game_dir, orig_dir, profiles_root, true, false, "", error_out, hooks);
}

inline bool BackupCurrentSavesLocked(const ScopedProcessLock&     lock,
                                     const std::filesystem::path& save_game_dir,
                                     const std::filesystem::path& profiles_root,
                                     const std::string&           backup_prefix,
                                     std::string*                 created_dir_out,
                                     std::string*                 error_out,
                                     const FaultHooks*            hooks = nullptr) {
	if (!EnsureOriginalBackupLocked(lock, save_game_dir, profiles_root, error_out, hooks)) {
		return false;
	}
	TreeClassification cur_tc;
	if (!ClassifySaveTree(save_game_dir, cur_tc, nullptr, error_out)) return false;
	if (cur_tc.kind == SaveTreeKind::Missing || cur_tc.kind == SaveTreeKind::Empty) return true;
	if (!IsRecognizedNonEmptyKind(cur_tc.kind)) {
		if (error_out) {
			*error_out = "Active _SaveData/PPSA26344 is non-empty with unrecognized contents (" + cur_tc.detail +
			             "); aborting backup.";
		}
		return false;
	}

	const auto dated_dir = profiles_root / (backup_prefix + UniqueTag());
	Manifest   dated_manifest;
	if (!CopyAndVerifyDirectoryExclusive(save_game_dir, dated_dir, profiles_root, &dated_manifest, error_out, hooks) ||
	    !WriteManifestFile(dated_dir, dated_manifest, error_out)) {
		(void)RemoveEntrySafe(dated_dir, profiles_root, nullptr);
		return false;
	}
	// Verify backup read-back from disk before advancing _backup_last.
	std::string verify_err;
	if (VerifyBackupDir(dated_dir, false, &verify_err) != BackupDirStatus::Valid) {
		if (error_out) *error_out = "Created backup failed read-back verification: " + verify_err;
		return false;
	}
	if (created_dir_out) *created_dir_out = dated_dir.string();

	const auto last_dir = profiles_root / std::string(BACKUP_LAST_NAME);
	return ReplaceDirTransactionalLocked(lock, dated_dir, last_dir, profiles_root, true, false, "", error_out, hooks);
}

// High-level locked operations (each acquires ONE ScopedProcessLock for both roots, runs recovery first).

inline bool RecoverBothRootsSafe(const std::filesystem::path& save_root,
                                 const std::filesystem::path& profiles_root,
                                 std::string*                 message_out,
                                 std::string*                 error_out) {
	ScopedProcessLock lock;
	if (!lock.Acquire(profiles_root / std::string(LOCK_FILE_NAME), error_out)) return false;
	std::string m1, m2;
	if (!RecoverPendingTransactionsLocked(lock, save_root, &m1, error_out)) return false;
	if (!RecoverPendingTransactionsLocked(lock, profiles_root, &m2, error_out)) return false;
	if (message_out) {
		if (!m1.empty() && !m2.empty()) *message_out = m1 + " " + m2;
		else *message_out = !m1.empty() ? m1 : m2;
	}
	return true;
}

inline bool LoadSavePayloadSafe(const std::filesystem::path& save_root,
                                const std::filesystem::path& save_game_dir,
                                const std::filesystem::path& profiles_root,
                                const std::filesystem::path& src_payload_dir,
                                std::string*                 backup_dir_out,
                                SaveTreeKind*                loaded_kind_out,
                                std::string*                 error_out,
                                const FaultHooks*            hooks = nullptr) {
	ScopedProcessLock lock;
	if (!lock.Acquire(profiles_root / std::string(LOCK_FILE_NAME), error_out)) return false;
	if (!RecoverPendingTransactionsLocked(lock, save_root, nullptr, error_out) ||
	    !RecoverPendingTransactionsLocked(lock, profiles_root, nullptr, error_out)) {
		return false;
	}

	TreeClassification src_tc;
	if (!ClassifySaveTree(src_payload_dir, src_tc, nullptr, error_out) || !IsRecognizedNonEmptyKind(src_tc.kind)) {
		if (error_out && error_out->empty()) {
			*error_out = "Selected save is not valid (kind=" + std::string(SaveTreeKindToString(src_tc.kind)) +
			             (src_tc.detail.empty() ? "" : (": " + src_tc.detail)) + ").";
		}
		return false;
	}
	// M00-A: capture active SHA before backup and re-verify active hasn't changed after backup before replacing it.
	TreeClassification active_before;
	if (!ClassifySaveTree(save_game_dir, active_before, nullptr, error_out)) return false;
	if (!BackupCurrentSavesLocked(lock, save_game_dir, profiles_root, "_backup_load_", backup_dir_out, error_out, hooks)) {
		return false;
	}
	const TargetExpectation active_exp =
	    IsRecognizedNonEmptyKind(active_before.kind) ? TargetExpectation::MustMatchSha256 : TargetExpectation::AnyRecognizedOrMissing;
	// Load entire recognized tree as-is without silently mixing unrelated sce_sdmemory across different saves!
	if (!ReplaceDirTransactionalLocked(lock, src_payload_dir, save_game_dir, save_root, false, false,
	                                   IsRecognizedNonEmptyKind(active_before.kind) ? active_before.tree_sha256 : "",
	                                   error_out, hooks, active_exp)) {
		return false;
	}
	if (loaded_kind_out) *loaded_kind_out = src_tc.kind;
	return true;
}

inline bool SnapshotCurrentSavesSafe(const std::filesystem::path& save_root,
                                     const std::filesystem::path& save_game_dir,
                                     const std::filesystem::path& profiles_root,
                                     const std::string&           profile_name,
                                     const std::string&           expected_existing_sha256,
                                     std::string*                 error_out,
                                     const FaultHooks*            hooks = nullptr,
                                     TargetExpectation            expectation = TargetExpectation::MustBeMissing) {
	if (!IsValidProfileName(profile_name, false)) {
		if (error_out) *error_out = "Invalid or reserved profile name: " + profile_name;
		return false;
	}
	ScopedProcessLock lock;
	if (!lock.Acquire(profiles_root / std::string(LOCK_FILE_NAME), error_out)) return false;
	if (!RecoverPendingTransactionsLocked(lock, save_root, nullptr, error_out) ||
	    !RecoverPendingTransactionsLocked(lock, profiles_root, nullptr, error_out)) {
		return false;
	}
	TreeClassification cur_tc;
	if (!ClassifySaveTree(save_game_dir, cur_tc, nullptr, error_out) || !IsRecognizedNonEmptyKind(cur_tc.kind)) {
		if (error_out && error_out->empty()) {
			*error_out = "Active saves are not a recognized non-empty tree (kind=" +
			             std::string(SaveTreeKindToString(cur_tc.kind)) + "); snapshot aborted.";
		}
		return false;
	}
	const auto dest_dir = profiles_root / profile_name;
	const TargetExpectation eff_exp =
	    !expected_existing_sha256.empty() ? TargetExpectation::MustMatchSha256 : expectation;
	return ReplaceDirTransactionalLocked(lock, save_game_dir, dest_dir, profiles_root, true, false,
	                                     expected_existing_sha256, error_out, hooks, eff_exp);
}

inline bool RestoreFromBackupSafe(const std::filesystem::path& save_root,
                                  const std::filesystem::path& save_game_dir,
                                  const std::filesystem::path& profiles_root,
                                  bool*                        used_orig_out,
                                  std::string*                 pre_restore_backup_out,
                                  std::string*                 error_out,
                                  const FaultHooks*            hooks = nullptr) {
	ScopedProcessLock lock;
	if (!lock.Acquire(profiles_root / std::string(LOCK_FILE_NAME), error_out)) return false;
	if (!RecoverPendingTransactionsLocked(lock, save_root, nullptr, error_out) ||
	    !RecoverPendingTransactionsLocked(lock, profiles_root, nullptr, error_out)) {
		return false;
	}

	const auto  orig_dir = profiles_root / std::string(BACKUP_ORIGINAL_NAME);
	const auto  last_dir = profiles_root / std::string(BACKUP_LAST_NAME);
	std::string reason_orig, reason_last;
	const auto  st_orig = VerifyBackupDir(orig_dir, true, &reason_orig);
	const auto  st_last = VerifyBackupDir(last_dir, false, &reason_last);

	std::filesystem::path src_dir;
	bool                  used_orig = false;
	if (st_orig == BackupDirStatus::Valid) {
		src_dir   = orig_dir;
		used_orig = true;
	} else if (st_orig == BackupDirStatus::Disputed) {
		if (error_out) *error_out = "Refusing restore: _backup_original is disputed (" + reason_orig + ").";
		return false;
	} else if (st_last == BackupDirStatus::Valid) {
		src_dir   = last_dir;
		used_orig = false;
	} else {
		if (error_out) *error_out = "No valid verified backup directory found in _SaveDataProfiles.";
		return false;
	}

	// M00-A P0 fix: classify active save_game_dir BEFORE restore!
	// - Unknown/Error -> BLOCK restore (never overwrite unrecognized active files!).
	// - ANY recognized non-empty tree (Slots, SceneMemory, Mixed) -> ALWAYS snapshot & verify _pre_restore_<tag>!
	TreeClassification cur_tc;
	if (!ClassifySaveTree(save_game_dir, cur_tc, nullptr, error_out)) return false;
	if (cur_tc.kind == SaveTreeKind::Unknown || cur_tc.kind == SaveTreeKind::Error) {
		if (error_out) {
			*error_out = "Refusing restore: active _SaveData/PPSA26344 has unrecognized/unknown contents (" +
			             cur_tc.detail + ").";
		}
		return false;
	}
	if (IsRecognizedNonEmptyKind(cur_tc.kind)) {
		const auto pre_dir = profiles_root / ("_pre_restore_" + UniqueTag());
		Manifest   pre_manifest;
		if (!CopyAndVerifyDirectoryExclusive(save_game_dir, pre_dir, profiles_root, &pre_manifest, error_out, hooks) ||
		    !WriteManifestFile(pre_dir, pre_manifest, error_out)) {
			(void)RemoveEntrySafe(pre_dir, profiles_root, nullptr);
			return false;
		}
		std::string v_err;
		if (VerifyBackupDir(pre_dir, false, &v_err) != BackupDirStatus::Valid) {
			if (error_out) *error_out = "Pre-restore backup failed read-back verification: " + v_err;
			return false;
		}
		if (pre_restore_backup_out) *pre_restore_backup_out = pre_dir.string();
	}

	// M00-A: re-verify active save_game_dir matches pre-restore snapshot SHA before replacing it!
	const TargetExpectation restore_exp =
	    IsRecognizedNonEmptyKind(cur_tc.kind) ? TargetExpectation::MustMatchSha256 : TargetExpectation::AnyRecognizedOrMissing;
	if (!ReplaceDirTransactionalLocked(lock, src_dir, save_game_dir, save_root, false, false,
	                                   IsRecognizedNonEmptyKind(cur_tc.kind) ? cur_tc.tree_sha256 : "",
	                                   error_out, hooks, restore_exp)) {
		return false;
	}
	if (used_orig_out) *used_orig_out = used_orig;
	return true;
}

// M00-C + P1 fix: LeaveOnlySelectedSlotSafe refuses SceneMemory/Unknown and swaps atomically via verified staging!
inline bool LeaveOnlySelectedSlotSafe(const std::filesystem::path& save_root,
                                      const std::filesystem::path& save_game_dir,
                                      const std::filesystem::path& profiles_root,
                                      const std::string&           selected_slot,
                                      int*                         removed_count_out,
                                      std::string*                 backup_dir_out,
                                      std::string*                 error_out,
                                      const FaultHooks*            hooks = nullptr) {
	if (!IsValidProfileName(selected_slot, true) || !IsSlotEntryName(selected_slot)) {
		if (error_out) *error_out = "Selected slot name is not valid: " + selected_slot;
		return false;
	}
	ScopedProcessLock lock;
	if (!lock.Acquire(profiles_root / std::string(LOCK_FILE_NAME), error_out)) return false;
	if (!RecoverPendingTransactionsLocked(lock, save_root, nullptr, error_out) ||
	    !RecoverPendingTransactionsLocked(lock, profiles_root, nullptr, error_out)) {
		return false;
	}

	TreeClassification cur_tc;
	Manifest           cur_manifest;
	if (!ClassifySaveTree(save_game_dir, cur_tc, &cur_manifest, error_out)) return false;
	if (cur_tc.kind != SaveTreeKind::Slots && cur_tc.kind != SaveTreeKind::Mixed) {
		if (error_out) {
			*error_out = "LeaveOnly is disabled for save tree kind '" +
			             std::string(SaveTreeKindToString(cur_tc.kind)) + "'.";
		}
		return false;
	}

	// Build a clean isolated staging tree inside profiles_root (keeping selected_slot + sce_sdmemory),
	// verify every file, back up current active saves, then atomically swap via ReplaceDirTransactionalLocked!
	int                   removed_slots = 0;
	bool                  found_selected = false;
	std::set<std::string> seen_removed_slots;
	for (const auto& f: cur_manifest.files) {
		const auto slash = f.rel_path.find('/');
		const std::string top = (slash == std::string::npos) ? f.rel_path : f.rel_path.substr(0, slash);
		if (EqualsIgnoreCase(top, selected_slot)) {
			if (f.size > 0) found_selected = true;
		} else if (IsSlotEntryName(top)) {
			seen_removed_slots.insert(ToLowerAscii(top));
		}
	}
	removed_slots = static_cast<int>(seen_removed_slots.size());
	if (!found_selected) {
		if (error_out) *error_out = "Selected slot not found or empty on disk: " + selected_slot;
		return false;
	}

	if (!BackupCurrentSavesLocked(lock, save_game_dir, profiles_root, "_backup_slots_", backup_dir_out, error_out, hooks)) {
		return false;
	}

	const auto iso_staging = profiles_root / ("_iso_slot_.__staging_" + UniqueTag() + "__");
	std::error_code ec;
	if (!std::filesystem::create_directory(iso_staging, ec) || ec) {
		if (error_out) *error_out = "Failed to create isolated staging dir: " + iso_staging.string();
		return false;
	}
	for (const auto& f: cur_manifest.files) {
		const auto slash = f.rel_path.find('/');
		const std::string top = (slash == std::string::npos) ? f.rel_path : f.rel_path.substr(0, slash);
		if (IsSlotEntryName(top) && !EqualsIgnoreCase(top, selected_slot)) {
			continue; // omit sibling slots
		}
		const auto src_file = save_game_dir / f.rel_path;
		const auto dst_file = iso_staging / f.rel_path;
		if (hooks && hooks->fail_copy_file && hooks->fail_copy_file(src_file)) {
			(void)RemoveEntrySafe(iso_staging, profiles_root, nullptr);
			if (error_out) *error_out = "Injected copy failure during LeaveOnly staging.";
			return false;
		}
		std::filesystem::create_directories(dst_file.parent_path(), ec);
		if (ec) {
			(void)RemoveEntrySafe(iso_staging, profiles_root, nullptr);
			if (error_out) *error_out = "Failed to create parent dir during LeaveOnly staging.";
			return false;
		}
		std::filesystem::copy_file(src_file, dst_file, std::filesystem::copy_options::none, ec);
		if (ec) {
			(void)RemoveEntrySafe(iso_staging, profiles_root, nullptr);
			if (error_out) *error_out = "Failed to copy file during LeaveOnly staging: " + f.rel_path;
			return false;
		}
	}

	const bool ok = ReplaceDirTransactionalLocked(lock, iso_staging, save_game_dir, save_root, false, false,
	                                              cur_tc.tree_sha256, error_out, hooks);
	(void)RemoveEntrySafe(iso_staging, profiles_root, nullptr);
	if (!ok) return false;
	if (removed_count_out) *removed_count_out = removed_slots;
	return true;
}

} // namespace DevSaveCore

#endif // DEV_SAVE_MANAGER_CORE_H
