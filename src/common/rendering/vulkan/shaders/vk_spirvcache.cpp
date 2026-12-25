/*
** vk_spirvcache.cpp
**
** Keeps compiled shaders between runs
**
**---------------------------------------------------------------------------
**
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include <cstring>
#include <memory>

#include "vk_spirvcache.h"
#include "cmdlib.h"
#include "files.h"
#include "i_specialpaths.h"
#include "md5.h"
#include "version.h"

static const char SpirvMagic[8] = { 'S', 'P', 'V', 'C', 'A', 'C', 'H', '1' };
static constexpr size_t KeySize = 16, MaxBytes = 32 << 20;

static std::string SpirvDigest(const void* data, size_t size)
{
	uint8_t digest[KeySize];
	MD5Context md5;
	md5.Update((const uint8_t*)data, (unsigned)size);
	md5.Final(digest);
	return std::string((const char*)digest, KeySize);
}

VkSpirvCache::VkSpirvCache()
{
	FString path = M_GetCachePath(true);
	CreatePath(path.GetChars());
	Filename = path + "/vulkanspirvcache";
	Load();
	ShaderBuilder::Cache = this;
}

VkSpirvCache::~VkSpirvCache()
{
	if (ShaderBuilder::Cache == this) ShaderBuilder::Cache = nullptr;
	if (Changed) Save();
}

std::string VkSpirvCache::Key(int stage, bool vulkan12, const std::vector<std::pair<std::string, std::string>>& sources)
{
	uint8_t digest[KeySize];
	MD5Context md5;
	// [Karto] The hash stands for the compiler and its options, which only change with the engine.
	const char* version = GetGitHash();
	md5.Update((const uint8_t*)version, (unsigned)strlen(version));
	const uint8_t target[2] = { uint8_t(stage), uint8_t(vulkan12) };
	md5.Update(target, sizeof(target));
	for (const auto& source : sources)
	{
		const uint64_t size = source.second.size();
		md5.Update((const uint8_t*)&size, sizeof(size));
		md5.Update((const uint8_t*)source.second.data(), (unsigned)size);
	}
	md5.Final(digest);
	return std::string((const char*)digest, KeySize);
}

bool VkSpirvCache::Find(const std::string& key, std::vector<unsigned int>& spirv)
{
	auto it = Entries.find(key);
	if (it == Entries.end()) return false;
	it->second.Used = true;
	spirv = it->second.Spirv;
	return true;
}

void VkSpirvCache::Add(const std::string& key, const std::vector<unsigned int>& spirv)
{
	Entries[key] = { spirv, true };
	Changed = true;
}

void VkSpirvCache::Load()
{
	FileReader fr;
	if (!fr.OpenFile(Filename.GetChars())) return;
	std::vector<uint8_t> data(fr.GetLength());
	const size_t start = sizeof(SpirvMagic) + KeySize;
	if (data.size() < start || fr.Read(data.data(), data.size()) != (FileReader::Size)data.size()) return;
	if (memcmp(data.data(), SpirvMagic, sizeof(SpirvMagic)) != 0 ||
		SpirvDigest(&data[start], data.size() - start) != std::string((const char*)&data[sizeof(SpirvMagic)], KeySize)) return;
	for (size_t at = start; at + KeySize + 4 <= data.size();)
	{
		uint32_t words;
		memcpy(&words, &data[at + KeySize], 4);
		if (words > (data.size() - at - KeySize - 4) / 4) break;
		auto& entry = Entries[std::string((const char*)&data[at], KeySize)];
		entry.Spirv.resize(words);
		memcpy(entry.Spirv.data(), data.data() + at + KeySize + 4, size_t(words) * 4);
		at += KeySize + 4 + size_t(words) * 4;
	}
}

void VkSpirvCache::Save()
{
	size_t total = 0;
	for (const auto& [key, entry] : Entries) total += entry.Spirv.size() * 4;
	std::vector<uint8_t> data;
	for (const auto& [key, entry] : Entries)
	{
		if (total > MaxBytes && !entry.Used) continue;
		const uint32_t words = (uint32_t)entry.Spirv.size();
		data.insert(data.end(), key.begin(), key.end());
		data.insert(data.end(), (const uint8_t*)&words, (const uint8_t*)&words + 4);
		data.insert(data.end(), (const uint8_t*)entry.Spirv.data(), (const uint8_t*)(entry.Spirv.data() + words));
	}
	std::unique_ptr<FileWriter> fw(FileWriter::Open(Filename.GetChars()));
	if (!fw) return;
	const std::string digest = SpirvDigest(data.data(), data.size());
	fw->Write(SpirvMagic, sizeof(SpirvMagic));
	fw->Write(digest.data(), KeySize);
	fw->Write(data.data(), data.size());
}
