#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// [Karto] Nodes are 32 bytes, triangles 48, texels 20: hw_bakedao.cpp and the shader in vk_bakedao.cpp share the layout.
struct FBakedAOTrace
{
	struct FWrite
	{
		bool Triangles;
		size_t Offset, Bytes;
		const void* Data;
	};

	const void* Nodes = nullptr;
	const void* Triangles = nullptr;
	uint32_t NodeCount = 0, TriangleCount = 0, PoolNodes = 0, PoolTriangles = 0;

	std::vector<FWrite> Writes;
	const void* Texels = nullptr;
	uint32_t TexelCount = 0, PoolRoot = 0;
	float Radius = 80.f, Strength = 0.7f, Exponent = 1.8f, Bias = 0.2f;
};
