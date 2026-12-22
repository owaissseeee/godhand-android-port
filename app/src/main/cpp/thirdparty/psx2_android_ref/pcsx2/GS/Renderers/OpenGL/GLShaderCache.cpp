// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/Renderers/OpenGL/GLShaderCache.h"
#include "GS/GS.h"
#include "GS/GSShaderCompileIndicator.h"
#include "GSDeepProfiler.h"
#include <chrono>

#include "Config.h"
#include "ShaderCacheVersion.h"

#include "common/FileSystem.h"
#include "common/Console.h"
#include "common/MD5Digest.h"
#include "common/Path.h"
#include "common/StringUtil.h"
#include "common/Timer.h"
#if defined(__ANDROID__)
#include <android/log.h>
#endif

namespace {
#pragma pack(push, 1)
struct CacheIndexEntry
{
	u64 vertex_source_hash_low;
	u64 vertex_source_hash_high;
	u32 vertex_source_length;
	u64 fragment_source_hash_low;
	u64 fragment_source_hash_high;
	u32 fragment_source_length;
	u32 file_offset;
	u32 blob_size;
	u32 blob_format;
};
#pragma pack(pop)
}

GLShaderCache::GLShaderCache() = default;

GLShaderCache::~GLShaderCache()
{
	Close();
}

bool GLShaderCache::CacheIndexKey::operator==(const CacheIndexKey& key) const
{
	return (vertex_source_hash_low == key.vertex_source_hash_low &&
			vertex_source_hash_high == key.vertex_source_hash_high &&
			vertex_source_length == key.vertex_source_length &&
			fragment_source_hash_low == key.fragment_source_hash_low &&
			fragment_source_hash_high == key.fragment_source_hash_high &&
			fragment_source_length == key.fragment_source_length);
}

bool GLShaderCache::CacheIndexKey::operator!=(const CacheIndexKey& key) const
{
	return (vertex_source_hash_low != key.vertex_source_hash_low ||
			vertex_source_hash_high != key.vertex_source_hash_high ||
			vertex_source_length != key.vertex_source_length ||
			fragment_source_hash_low != key.fragment_source_hash_low ||
			fragment_source_hash_high != key.fragment_source_hash_high ||
			fragment_source_length != key.fragment_source_length);
}

bool GLShaderCache::Open()
{
	m_program_binary_supported = GLAD_GL_ARB_get_program_binary || GLAD_GL_OES_get_program_binary || GLAD_GL_ES_VERSION_3_0;
	if (m_program_binary_supported)
	{
		// check that there's at least one format and the extension isn't being "faked"
		GLint num_formats = 0;
		glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &num_formats);
		Console.WriteLn("%u program binary formats supported by driver", num_formats);
		m_program_binary_supported = (num_formats > 0);
	}

	if (!m_program_binary_supported)
	{
		Console.Warning("Your GL driver does not support program binaries. Hopefully it has a built-in cache.");
		return true;
	}

	if (!GSConfig.DisableShaderCache)
	{
		const std::string index_filename = GetIndexFileName();
		const std::string blob_filename = GetBlobFileName();

		if (ReadExisting(index_filename, blob_filename))
		{
			StartWriterThread();
			return true;
		}

		if (CreateNew(index_filename, blob_filename))
		{
			StartWriterThread();
			return true;
		}
		return false;
	}

	return true;
}

bool GLShaderCache::CreateNew(const std::string& index_filename, const std::string& blob_filename)
{
	if (FileSystem::FileExists(index_filename.c_str()))
	{
		Console.Warning("Removing existing index file '%s'", index_filename.c_str());
		FileSystem::DeleteFilePath(index_filename.c_str());
	}
	if (FileSystem::FileExists(blob_filename.c_str()))
	{
		Console.Warning("Removing existing blob file '%s'", blob_filename.c_str());
		FileSystem::DeleteFilePath(blob_filename.c_str());
	}

	m_index_file = FileSystem::OpenCFile(index_filename.c_str(), "wb");
	if (!m_index_file)
	{
		Console.Error("Failed to open index file '%s' for writing", index_filename.c_str());
		return false;
	}

	const u32 file_version = SHADER_CACHE_VERSION;
	if (std::fwrite(&file_version, sizeof(file_version), 1, m_index_file) != 1)
	{
		Console.Error("Failed to write version to index file '%s'", index_filename.c_str());
		std::fclose(m_index_file);
		m_index_file = nullptr;
		FileSystem::DeleteFilePath(index_filename.c_str());
		return false;
	}

	m_blob_file = FileSystem::OpenCFile(blob_filename.c_str(), "w+b");
	if (!m_blob_file)
	{
		Console.Error("Failed to open blob file '%s' for writing", blob_filename.c_str());
		std::fclose(m_index_file);
		m_index_file = nullptr;
		FileSystem::DeleteFilePath(index_filename.c_str());
		return false;
	}

	return true;
}

bool GLShaderCache::ReadExisting(const std::string& index_filename, const std::string& blob_filename)
{
	m_index_file = FileSystem::OpenCFile(index_filename.c_str(), "r+b");
	if (!m_index_file)
	{
		// special case here: when there's a sharing violation (i.e. two instances running),
		// we don't want to blow away the cache. so just continue without a cache.
		if (errno == EACCES)
		{
			Console.WriteLn("Failed to open shader cache index with EACCES, are you running two instances?");
			return true;
		}

		return false;
	}

	u32 file_version = 0;
	if (std::fread(&file_version, sizeof(file_version), 1, m_index_file) != 1 || file_version != SHADER_CACHE_VERSION)
	{
		Console.Error("Bad file/data version in '%s'", index_filename.c_str());
		std::fclose(m_index_file);
		m_index_file = nullptr;
		return false;
	}

	m_blob_file = FileSystem::OpenCFile(blob_filename.c_str(), "a+b");
	if (!m_blob_file)
	{
		Console.Error("Blob file '%s' is missing", blob_filename.c_str());
		std::fclose(m_index_file);
		m_index_file = nullptr;
		return false;
	}

	std::fseek(m_blob_file, 0, SEEK_END);
	const u32 blob_file_size = static_cast<u32>(std::ftell(m_blob_file));

	{
		std::lock_guard<std::mutex> lock(m_index_mutex);
		for (;;)
		{
			CacheIndexEntry entry;
			if (std::fread(&entry, sizeof(entry), 1, m_index_file) != 1 ||
				(entry.file_offset + entry.blob_size) > blob_file_size)
			{
				if (std::feof(m_index_file))
					break;

				Console.Error("Failed to read entry from '%s', corrupt file?", index_filename.c_str());
				m_index.clear();
				std::fclose(m_blob_file);
				m_blob_file = nullptr;
				std::fclose(m_index_file);
				m_index_file = nullptr;
				return false;
			}

			const CacheIndexKey key{entry.vertex_source_hash_low, entry.vertex_source_hash_high, entry.vertex_source_length,
				entry.fragment_source_hash_low, entry.fragment_source_hash_high, entry.fragment_source_length};
			const CacheIndexData data{entry.file_offset, entry.blob_size, entry.blob_format};
			m_index.emplace(key, data);
		}
	}

	constexpr u32 kMaxPreloadBytes = 64u * 1024u * 1024u;
	m_preloaded_blobs.clear();
	if (blob_file_size > 0 && blob_file_size <= kMaxPreloadBytes)
	{
		m_preloaded_blobs.resize(blob_file_size);
		if (std::fseek(m_blob_file, 0, SEEK_SET) != 0 ||
			std::fread(m_preloaded_blobs.data(), 1, blob_file_size, m_blob_file) != blob_file_size)
		{
			Console.Warning("Failed to preload shader cache blob file into memory; falling back to disk reads.");
			m_preloaded_blobs.clear();
		}
	}

#if defined(__ANDROID__)
	__android_log_print(ANDROID_LOG_INFO, "pcsx2-gs",
		"GLShaderCache: loaded %zu entries (%u KB preloaded in RAM)",
		m_index.size(), static_cast<unsigned>(m_preloaded_blobs.size() / 1024u));
#endif
	Console.WriteLn("Read %zu entries from '%s'", m_index.size(), index_filename.c_str());
	return true;
}

void GLShaderCache::StartWriterThread()
{
	if (m_writer_thread.joinable() || !m_blob_file || !m_index_file)
		return;
	m_writer_stop = false;
	m_writer_thread = std::thread([this]() {
		for (;;)
		{
			PendingDiskWrite item;
			{
				std::unique_lock<std::mutex> lock(m_writer_mutex);
				m_writer_cv.wait(lock, [this]() { return m_writer_stop || !m_write_queue.empty(); });
				if (m_write_queue.empty())
				{
					if (m_writer_stop)
						break;
					continue;
				}
				item = std::move(m_write_queue.front());
				m_write_queue.pop_front();
				WriteToBlobFile(item.key, item.data, item.format);
				if (m_write_queue.empty())
				{
					if (m_blob_file)
						std::fflush(m_blob_file);
					if (m_index_file)
						std::fflush(m_index_file);
				}
			}
		}
	});
}

void GLShaderCache::StopWriterThread()
{
	if (!m_writer_thread.joinable())
		return;
	{
		std::lock_guard<std::mutex> lock(m_writer_mutex);
		m_writer_stop = true;
	}
	m_writer_cv.notify_all();
	m_writer_thread.join();
}

void GLShaderCache::EnqueueBinaryWrite(const CacheIndexKey& key, std::vector<u8>&& prog_data, u32 prog_format)
{
	if (prog_data.empty() || !m_blob_file || !m_index_file)
		return;
	if (!m_writer_thread.joinable())
	{
		WriteToBlobFile(key, prog_data, prog_format);
		return;
	}
	{
		std::lock_guard<std::mutex> lock(m_writer_mutex);
		m_write_queue.push_back(PendingDiskWrite{key, std::move(prog_data), prog_format});
	}
	m_writer_cv.notify_one();
}

void GLShaderCache::DrainPendingBinaries(size_t max_count)
{
	if (max_count == 0 || m_pending_binaries.empty() || !m_program_binary_supported || !m_blob_file)
		return;

	size_t processed = 0;
	while (processed < max_count && !m_pending_binaries.empty())
	{
		const PendingBinarySave pending = m_pending_binaries.back();
		m_pending_binaries.pop_back();
		++processed;

		if (pending.program_id == 0 || !glIsProgram(pending.program_id))
			continue;

		{
			std::lock_guard<std::mutex> lock(m_index_mutex);
			if (m_index.find(pending.key) != m_index.end())
				continue;
		}

		GLint binary_size = 0;
		glGetProgramiv(pending.program_id, GL_PROGRAM_BINARY_LENGTH, &binary_size);
		if (binary_size <= 0)
			continue;

		std::vector<u8> prog_data(static_cast<size_t>(binary_size));
		GLenum format = 0;
		GLsizei written_size = 0;
		glGetProgramBinary(pending.program_id, binary_size, &written_size, &format, prog_data.data());
		if (written_size <= 0 || glGetError() != GL_NO_ERROR)
			continue;

		prog_data.resize(static_cast<size_t>(written_size));
		EnqueueBinaryWrite(pending.key, std::move(prog_data), static_cast<u32>(format));
	}
}

void GLShaderCache::FlushPendingBinaries()
{
	DrainPendingBinaries(static_cast<size_t>(-1));
}

void GLShaderCache::Close()
{
	FlushPendingBinaries();
	StopWriterThread();
	m_pending_binaries.clear();
	m_preloaded_blobs.clear();
	{
		std::lock_guard<std::mutex> lock(m_index_mutex);
		m_index.clear();
	}
	if (m_index_file)
	{
		std::fclose(m_index_file);
		m_index_file = nullptr;
	}
	if (m_blob_file)
	{
		std::fclose(m_blob_file);
		m_blob_file = nullptr;
	}
}

bool GLShaderCache::Recreate()
{
	StopWriterThread();
	m_pending_binaries.clear();
	m_preloaded_blobs.clear();
	{
		std::lock_guard<std::mutex> lock(m_index_mutex);
		m_index.clear();
	}
	if (m_index_file)
	{
		std::fclose(m_index_file);
		m_index_file = nullptr;
	}
	if (m_blob_file)
	{
		std::fclose(m_blob_file);
		m_blob_file = nullptr;
	}

	const std::string index_filename = GetIndexFileName();
	const std::string blob_filename = GetBlobFileName();

	if (CreateNew(index_filename, blob_filename))
	{
		StartWriterThread();
		return true;
	}
	return false;
}

GLShaderCache::CacheIndexKey GLShaderCache::GetCacheKey(
	const std::string_view vertex_shader, const std::string_view fragment_shader)
{
	union ShaderHash
	{
		struct
		{
			u64 low;
			u64 high;
		};
		u8 bytes[16];
	};

	ShaderHash vertex_hash = {};
	ShaderHash fragment_hash = {};

	MD5Digest digest;
	if (!vertex_shader.empty())
	{
		digest.Update(vertex_shader.data(), static_cast<u32>(vertex_shader.length()));
		digest.Final(vertex_hash.bytes);
	}

	if (!fragment_shader.empty())
	{
		digest.Reset();
		digest.Update(fragment_shader.data(), static_cast<u32>(fragment_shader.length()));
		digest.Final(fragment_hash.bytes);
	}

	return CacheIndexKey{vertex_hash.low, vertex_hash.high, static_cast<u32>(vertex_shader.length()), fragment_hash.low,
		fragment_hash.high, static_cast<u32>(fragment_shader.length())};
}

std::string GLShaderCache::GetIndexFileName() const
{
	return Path::Combine(EmuFolders::Cache, "gl_programs.idx");
}

std::string GLShaderCache::GetBlobFileName() const
{
	return Path::Combine(EmuFolders::Cache, "gl_programs.bin");
}

std::optional<GLProgram> GLShaderCache::GetProgram(
	const std::string_view vertex_shader, const std::string_view fragment_shader, const PreLinkCallback& callback,
	bool defer_binary_save)
{
	if (!m_program_binary_supported || !m_blob_file)
	{
#ifdef PCSX2_DEVBUILD
		Common::Timer timer;
#endif

		std::optional<GLProgram> res = CompileProgram(vertex_shader, fragment_shader, callback, false);

#ifdef PCSX2_DEVBUILD
		Console.WriteLn("Time to compile shader without caching: %.2fms", timer.GetTimeMilliseconds());
#endif
		return res;
	}

	const auto key = GetCacheKey(vertex_shader, fragment_shader);
	CacheIndexData entry_data{};
	bool found = false;
	{
		std::lock_guard<std::mutex> lock(m_index_mutex);
		auto iter = m_index.find(key);
		if (iter != m_index.end())
		{
			entry_data = iter->second;
			found = true;
		}
	}
	if (!found)
		return CompileAndAddProgram(key, vertex_shader, fragment_shader, callback, defer_binary_save);

#ifdef PCSX2_DEVBUILD
	Common::Timer timer;
#endif
	GLProgram prog;
	bool loaded = false;
	if (!m_preloaded_blobs.empty() &&
		static_cast<size_t>(entry_data.file_offset) + entry_data.blob_size <= m_preloaded_blobs.size())
	{
		loaded = prog.CreateFromBinary(
			m_preloaded_blobs.data() + entry_data.file_offset, entry_data.blob_size, entry_data.blob_format);
	}
	else
	{
		std::vector<u8> data(entry_data.blob_size);
		bool read_ok = false;
		{
			std::lock_guard<std::mutex> lock(m_writer_mutex);
			read_ok = (std::fseek(m_blob_file, entry_data.file_offset, SEEK_SET) == 0 &&
				std::fread(data.data(), 1, entry_data.blob_size, m_blob_file) == entry_data.blob_size);
		}
		if (!read_ok)
		{
			Console.Error("Read blob from file failed");
			return {};
		}
		loaded = prog.CreateFromBinary(data.data(), static_cast<u32>(data.size()), entry_data.blob_format);
	}

	if (loaded)
	{
#ifdef PCSX2_DEVBUILD
		Console.WriteLn("Time to create program from binary: %.2fms", timer.GetTimeMilliseconds());
#endif
		if (pcsx2gs::prof::active())
			pcsx2gs::prof::recordGlProgramCompile(key.fragment_source_hash_low, 0u, true, false);

		return std::optional<GLProgram>(std::move(prog));
	}

	Console.Warning(
		"Failed to create program from binary, this may be due to a driver or GPU Change. Recreating cache.");
	if (!Recreate())
		return CompileProgram(vertex_shader, fragment_shader, callback, false);
	else
		return CompileAndAddProgram(key, vertex_shader, fragment_shader, callback, defer_binary_save);
}

bool GLShaderCache::GetProgram(GLProgram* out_program, const std::string_view vertex_shader,
	const std::string_view fragment_shader, const PreLinkCallback& callback /* = */, bool defer_binary_save)
{
	auto prog = GetProgram(vertex_shader, fragment_shader, callback, defer_binary_save);
	if (!prog)
		return false;

	*out_program = std::move(*prog);
	return true;
}

bool GLShaderCache::WriteToBlobFile(const CacheIndexKey& key, const std::vector<u8>& prog_data, u32 prog_format)
{
	if (!m_blob_file || std::fseek(m_blob_file, 0, SEEK_END) != 0)
		return false;

	CacheIndexData data;
	data.file_offset = static_cast<u32>(std::ftell(m_blob_file));
	data.blob_size = static_cast<u32>(prog_data.size());
	data.blob_format = prog_format;

	CacheIndexEntry entry = {};
	entry.vertex_source_hash_low = key.vertex_source_hash_low;
	entry.vertex_source_hash_high = key.vertex_source_hash_high;
	entry.vertex_source_length = key.vertex_source_length;
	entry.fragment_source_hash_low = key.fragment_source_hash_low;
	entry.fragment_source_hash_high = key.fragment_source_hash_high;
	entry.fragment_source_length = key.fragment_source_length;
	entry.file_offset = data.file_offset;
	entry.blob_size = data.blob_size;
	entry.blob_format = data.blob_format;

	if (std::fwrite(prog_data.data(), 1, entry.blob_size, m_blob_file) != entry.blob_size ||
		std::fwrite(&entry, sizeof(entry), 1, m_index_file) != 1)
	{
		Console.Error("Failed to write shader blob to file");
		return false;
	}

	{
		std::lock_guard<std::mutex> lock(m_index_mutex);
		m_index.emplace(key, data);
	}
	return true;
}

std::optional<GLProgram> GLShaderCache::CompileProgram(const std::string_view vertex_shader,
	const std::string_view fragment_shader, const PreLinkCallback& callback, bool set_retrievable)
{
	const GSShaderCompileIndicator::CompileTimer compile_timer;

	GLProgram prog;
	if (!prog.Compile(vertex_shader, fragment_shader))
		return std::nullopt;

	if (callback)
		callback(prog);

	if (set_retrievable)
		prog.SetBinaryRetrievableHint();

	if (!prog.Link())
		return std::nullopt;

	return std::optional<GLProgram>(std::move(prog));
}

std::optional<GLProgram> GLShaderCache::CompileComputeProgram(
	const std::string_view glsl, const PreLinkCallback& callback, bool set_retrievable)
{
	const GSShaderCompileIndicator::CompileTimer compile_timer;

	GLProgram prog;
	if (!prog.CompileCompute(glsl))
		return std::nullopt;

	if (callback)
		callback(prog);

	if (set_retrievable)
		prog.SetBinaryRetrievableHint();

	if (!prog.Link())
		return std::nullopt;

	return std::optional<GLProgram>(std::move(prog));
}

std::optional<GLProgram> GLShaderCache::CompileAndAddProgram(const CacheIndexKey& key,
	const std::string_view vertex_shader, const std::string_view fragment_shader, const PreLinkCallback& callback,
	bool defer_binary_save)
{
#ifdef PCSX2_DEVBUILD
	Common::Timer timer;
#endif

	const bool dpGlComp = pcsx2gs::prof::active();
	const auto dpGlT0 = dpGlComp ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
	std::optional<GLProgram> prog = CompileProgram(vertex_shader, fragment_shader, callback, true);
	if (dpGlComp)
	{
		const uint64_t ns = static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - dpGlT0).count());
		pcsx2gs::prof::recordGlProgramCompile(key.fragment_source_hash_low, ns, false, !prog.has_value());
	}
	if (!prog)
		return std::nullopt;

#ifdef PCSX2_DEVBUILD
	const float compile_time = timer.GetTimeMilliseconds();
	timer.Reset();
#endif

	if (defer_binary_save)
	{
		m_pending_binaries.push_back(PendingBinarySave{key, prog->GetID()});
		return prog;
	}

	std::vector<u8> prog_data;
	u32 prog_format = 0;
	if (!prog->GetBinary(&prog_data, &prog_format))
		return prog;

#ifdef PCSX2_DEVBUILD
	const float binary_time = timer.GetTimeMilliseconds();
	timer.Reset();
#endif

	EnqueueBinaryWrite(key, std::move(prog_data), prog_format);

#ifdef PCSX2_DEVBUILD
	const float write_time = timer.GetTimeMilliseconds();
	Console.WriteLn("Compiled and cached shader: Compile: %.2fms, Binary: %.2fms, Write: %.2fms", compile_time,
		binary_time, write_time);
#endif

	return prog;
}

std::optional<GLProgram> GLShaderCache::GetComputeProgram(const std::string_view glsl, const PreLinkCallback& callback)
{
	if (!m_program_binary_supported || !m_blob_file)
	{
#ifdef PCSX2_DEVBUILD
		Common::Timer timer;
#endif

		std::optional<GLProgram> res = CompileComputeProgram(glsl, callback, false);

#ifdef PCSX2_DEVBUILD
		Console.WriteLn("Time to compile shader without caching: %.2fms", timer.GetTimeMilliseconds());
#endif
		return res;
	}

	const auto key = GetCacheKey(glsl, std::string_view());
	CacheIndexData entry_data{};
	bool found = false;
	{
		std::lock_guard<std::mutex> lock(m_index_mutex);
		auto iter = m_index.find(key);
		if (iter != m_index.end())
		{
			entry_data = iter->second;
			found = true;
		}
	}
	if (!found)
		return CompileAndAddComputeProgram(key, glsl, callback);

#ifdef PCSX2_DEVBUILD
	Common::Timer timer;
#endif
	GLProgram prog;
	bool loaded = false;
	if (!m_preloaded_blobs.empty() &&
		static_cast<size_t>(entry_data.file_offset) + entry_data.blob_size <= m_preloaded_blobs.size())
	{
		loaded = prog.CreateFromBinary(
			m_preloaded_blobs.data() + entry_data.file_offset, entry_data.blob_size, entry_data.blob_format);
	}
	else
	{
		std::vector<u8> data(entry_data.blob_size);
		bool read_ok = false;
		{
			std::lock_guard<std::mutex> lock(m_writer_mutex);
			read_ok = (std::fseek(m_blob_file, entry_data.file_offset, SEEK_SET) == 0 &&
				std::fread(data.data(), 1, entry_data.blob_size, m_blob_file) == entry_data.blob_size);
		}
		if (!read_ok)
		{
			Console.Error("Read blob from file failed");
			return {};
		}
		loaded = prog.CreateFromBinary(data.data(), static_cast<u32>(data.size()), entry_data.blob_format);
	}

	if (loaded)
	{
#ifdef PCSX2_DEVBUILD
		Console.WriteLn("Time to create program from binary: %.2fms", timer.GetTimeMilliseconds());
#endif
		if (pcsx2gs::prof::active())
			pcsx2gs::prof::recordGlProgramCompile(key.fragment_source_hash_low, 0u, true, false);

		return std::optional<GLProgram>(std::move(prog));
	}

	Console.Warning(
		"Failed to create program from binary, this may be due to a driver or GPU Change. Recreating cache.");
	if (!Recreate())
		return CompileComputeProgram(glsl, callback, false);
	else
		return CompileAndAddComputeProgram(key, glsl, callback);
}

bool GLShaderCache::GetComputeProgram(
	GLProgram* out_program, const std::string_view glsl, const PreLinkCallback& callback)
{
	auto prog = GetComputeProgram(glsl, callback);
	if (!prog)
		return false;

	*out_program = std::move(*prog);
	return true;
}

std::optional<GLProgram> GLShaderCache::CompileAndAddComputeProgram(
	const CacheIndexKey& key, const std::string_view glsl, const PreLinkCallback& callback)
{
#ifdef PCSX2_DEVBUILD
	Common::Timer timer;
#endif

	std::optional<GLProgram> prog = CompileComputeProgram(glsl, callback, true);
	if (!prog)
		return std::nullopt;

#ifdef PCSX2_DEVBUILD
	const float compile_time = timer.GetTimeMilliseconds();
	timer.Reset();
#endif

	std::vector<u8> prog_data;
	u32 prog_format = 0;
	if (!prog->GetBinary(&prog_data, &prog_format))
		return prog;

#ifdef PCSX2_DEVBUILD
	const float binary_time = timer.GetTimeMilliseconds();
	timer.Reset();
#endif

	EnqueueBinaryWrite(key, std::move(prog_data), prog_format);

#ifdef PCSX2_DEVBUILD
	const float write_time = timer.GetTimeMilliseconds();
	Console.WriteLn("Compiled and cached compute shader: Compile: %.2fms, Binary: %.2fms, Write: %.2fms", compile_time,
		binary_time, write_time);
#endif

	return prog;
}
