#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

struct FFlatVertex;

constexpr uint32_t BakedAONoPlane = UINT32_MAX;

struct FBakedAOSurface
{
	uint32_t FirstIndex = 0, IndexCount = 0, FirstVertex = 0, VertexCount = 0;
	uint32_t Plane = BakedAONoPlane;
	bool Occludes = true;
	uint32_t Unit = 0;
};

struct FBakedAOLevel
{
	std::vector<FBakedAOSurface> Surfaces;
	const std::vector<uint32_t>* Indices = nullptr;
	const uint32_t* VertexRefs = nullptr;
	const float* PlaneHeights = nullptr;	// [Karto] HeightStride floats per plane, starting with a, b, 1/c, d
	size_t HeightStride = 0, PlaneCount = 0;
	std::vector<uint8_t> Movable;
	uint32_t PoolVertices = 0, PoolSurfaces = 0;
};

bool LayOutBakedAO(std::vector<FFlatVertex>& vertices, const FBakedAOLevel& level);
void CancelBakedAO();

void MoveBakedAOPlane(uint32_t plane, const float height[4]);
// [Karto] Must run before the vertices are uploaded.
void ReplaceBakedAOUnit(const std::vector<uint32_t>& previous, uint32_t surfaceBase, uint32_t vertexBase, std::vector<FFlatVertex>& vertices,
	const std::vector<uint32_t>& refs, const std::vector<uint32_t>& indices, const std::vector<FBakedAOSurface>& surfaces);
void ReleaseBakedAOPool();
void RestoreBakedAOUnit(const std::vector<uint32_t>& pooled, const std::vector<uint32_t>& baked);

void UpdateBakedAO(const std::function<bool(uint32_t unit)>& seen);
bool IsBakedAOReady();
void PrintBakedAOStats();
