/*
** vk_spirvcache.h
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

#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "zvulkan/vulkanbuilders.h"
#include "zstring.h"

class VkSpirvCache : public ShaderSpirvCache
{
public:
	VkSpirvCache();
	~VkSpirvCache();

	std::string Key(int stage, bool vulkan12, const std::vector<std::pair<std::string, std::string>>& sources) override;
	bool Find(const std::string& key, std::vector<unsigned int>& spirv) override;
	void Add(const std::string& key, const std::vector<unsigned int>& spirv) override;

private:
	struct Entry
	{
		std::vector<unsigned int> Spirv;
		bool Used = false;
	};

	void Load();
	void Save();

	FString Filename;
	std::unordered_map<std::string, Entry> Entries;
	bool Changed = false;
};
