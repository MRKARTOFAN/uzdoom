#include "hw_bakedao.h"
#include "flatvertices.h"
#include "hw_bakedaotrace.h"
#include "v_video.h"
#include "c_cvars.h"
#include "i_time.h"
#include "printf.h"
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

EXTERN_CVAR(Float, gl_ssao_strength)
EXTERN_CVAR(Float, gl_ssao_radius)
EXTERN_CVAR(Float, gl_ssao_exponent)
EXTERN_CVAR(Float, gl_ssao_bias)
CVAR(Float, r_bakedao_texel, 8.f, 0)
CVAR(Int, r_bakedao_texelsperframe, 32768, 0)
CVAR(Int, r_bakedao_updatetexels, 4096, 0)

namespace
{
	constexpr int AtlasSize = 4096;
	constexpr int MaxLayers = 32, LayerBudget = 4;
	constexpr size_t QueueChecks = 512;
	constexpr int MovableHeight = 16;
	constexpr size_t ChunkTexels = 4096, QueuedChunks = 64;
	constexpr uint32_t PoolTriangles = 65536, PoolNodes = PoolTriangles * 2;
	constexpr uint32_t UrgentTexels = 32768;

	struct FVec
	{
		float X = 0, Y = 0, Z = 0;
		FVec operator+(const FVec& o) const { return { X + o.X, Y + o.Y, Z + o.Z }; }
		FVec operator-(const FVec& o) const { return { X - o.X, Y - o.Y, Z - o.Z }; }
		FVec operator*(float s) const { return { X * s, Y * s, Z * s }; }
		bool operator==(const FVec&) const = default;
		float operator[](int i) const { return i == 0 ? X : i == 1 ? Y : Z; }
	};

	float Dot(const FVec& a, const FVec& b) { return a.X * b.X + a.Y * b.Y + a.Z * b.Z; }
	FVec Cross(const FVec& a, const FVec& b) { return { a.Y * b.Z - a.Z * b.Y, a.Z * b.X - a.X * b.Z, a.X * b.Y - a.Y * b.X }; }
	FVec Min(const FVec& a, const FVec& b) { return { std::min(a.X, b.X), std::min(a.Y, b.Y), std::min(a.Z, b.Z) }; }
	FVec Max(const FVec& a, const FVec& b) { return { std::max(a.X, b.X), std::max(a.Y, b.Y), std::max(a.Z, b.Z) }; }

	struct FBox
	{
		FVec Lo = { FLT_MAX, FLT_MAX, FLT_MAX }, Hi = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
		void Add(const FVec& p) { Lo = Min(Lo, p); Hi = Max(Hi, p); }
		void Add(const FBox& b) { Lo = Min(Lo, b.Lo); Hi = Max(Hi, b.Hi); }
		bool Empty() const { return Lo.X > Hi.X; }
		bool Touches(const FBox& b) const
		{
			return Lo.X <= b.Hi.X && Hi.X >= b.Lo.X && Lo.Y <= b.Hi.Y && Hi.Y >= b.Lo.Y && Lo.Z <= b.Hi.Z && Hi.Z >= b.Lo.Z;
		}
	};

	struct FTriangle
	{
		FVec V0;
		uint32_t Surface = 0;
		FVec E1;
		uint32_t Occludes = 0;
		FVec E2;
		uint32_t Ordinal = 0;
		FBox Bounds() const
		{
			FBox box;
			if (!Occludes && Surface == UINT32_MAX) return box;
			box.Add(V0);
			box.Add(V0 + E1);
			box.Add(V0 + E2);
			return box;
		}
	};

	struct FNode
	{
		FVec Lo;
		uint32_t First = 0;
		FVec Hi;
		uint32_t Count = 0;
	};

	struct FTree
	{
		std::vector<FTriangle> Triangles;
		std::vector<FNode> Nodes;
		std::vector<uint32_t> Parent, Leaf, Where;

		void Build(const std::atomic<bool>* cancel);
		static void SetBounds(FNode& node, const FBox& box)
		{
			// [Karto] The shader's slab test cannot see an inverted box, so an empty node becomes a point out of every ray's reach.
			node.Lo = box.Empty() ? FVec{ 1e9f, 1e9f, 1e9f } : box.Lo;
			node.Hi = box.Empty() ? FVec{ 1e9f, 1e9f, 1e9f } : box.Hi;
		}
		static FBox BoundsOf(const FNode& node)
		{
			FBox box;
			if (node.Lo.X < 1e9f) { box.Lo = node.Lo; box.Hi = node.Hi; }
			return box;
		}
		void Refit(uint32_t triangle, std::vector<uint32_t>& changed);
		template<class F> void Query(const FBox& box, F&& found) const;
	};

	struct FRect
	{
		int X0 = 0, Y0 = 0, X1 = 0, Y1 = 0;
		bool Empty() const { return X0 >= X1 || Y0 >= Y1; }
		void Add(const FRect& r)
		{
			if (r.Empty()) return;
			if (Empty()) *this = r;
			else *this = { std::min(X0, r.X0), std::min(Y0, r.Y0), std::max(X1, r.X1), std::max(Y1, r.Y1) };
		}
	};

	struct FSurface
	{
		uint32_t FirstIndex = 0, IndexCount = 0, FirstVertex = 0, VertexCount = 0;
		FBox Bounds;
		FVec Axis;
		int X = 0, Y = 0, Layer = -1, Width = 0, Height = 0;
		int AllocWidth = 0, AllocHeight = 0;
		float U0 = 0.f, V0 = 0.f, Texel = 8.f;
		uint32_t Unit = 0;
		int Cursor = 0, RowsLeft = 0;
		bool Flat = false, Stretched = false, Occludes = false, Alive = false, Queued = false;
		FRect Dirty;
	};

	struct FPoint
	{
		float U = 0, V = 0;
	};

	struct FTexel
	{
		float X, Y, Z;
		uint32_t Normal, Target;
	};

	struct FGeometry
	{
		std::vector<FVec> Positions;
		std::vector<FPoint> Coords;
		std::vector<uint32_t> Indices;
	};

	struct FJob
	{
		FGeometry Geometry;
		std::vector<FSurface> Surfaces;
		FTree Tree;
		std::atomic<bool> Cancel = false, TreeReady = false;
		std::mutex Lock;
		std::condition_variable Space;
		std::deque<std::vector<FTexel>> Chunks;
		bool Finished = false;
		std::thread Thread;
		void Run();

		~FJob()
		{
			{
				std::lock_guard<std::mutex> guard(Lock);
				Cancel = true;
			}
			Space.notify_all();
			if (Thread.joinable()) Thread.join();
		}
	};

	struct FShelf
	{
		int X = 0, Y = 0;
	};

	struct FState
	{
		FGeometry Geometry;
		std::vector<uint32_t> VertexPlane;
		std::vector<float> Heights;
		std::vector<FSurface> Surfaces;
		std::vector<std::vector<uint32_t>> PoolIndices;
		std::vector<std::vector<uint32_t>> PlaneSurfaces;
		std::vector<uint8_t> Movable;
		uint32_t BakedSurfaces = 0, BakedVertices = 0;
		float Texel = 8.f, Radius = 80.f;
		int Layers = 0, PoolY = 0;
		std::map<int, FShelf> Shelves;
		std::map<std::pair<int, int>, std::vector<FShelf>> Free;
		FTree Tree, Pool;
		std::vector<uint32_t> ChangedNodes, ChangedTriangles;
		std::vector<uint32_t> MovedPlanes;
		std::vector<uint8_t> PlaneMoved;
		std::vector<FBox> Regions;
		std::deque<uint32_t> Queue;
		std::vector<uint32_t> Urgent;
		std::unique_ptr<FJob> Job;
		bool TreeUploaded = false, PoolChanged = false, Baked = false, Failed = false;
		uint64_t CreatedFrame = 0, StartedMS = 0;
		uint64_t BakeTexels = 0, BakeMS = 0, UpdateTexels = 0, UpdateFrames = 0, UpdateNS = 0, MaxUpdateNS = 0, RegionCount = 0, StageNS[4] = {}, Moves = 0, Replaced = 0, Reused = 0,
			NoSpace = 0, MaxQueue = 0, Coarse = 0;
	};

	std::unique_ptr<FState> State;

	void FTree::Build(const std::atomic<bool>* cancel)
	{
		Nodes.clear();
		Parent.clear();
		Leaf.assign(Triangles.size(), 0);
		Where.assign(Triangles.size(), 0);
		Nodes.reserve(Triangles.size() + 1);
		Nodes.push_back({ {}, 0, {}, uint32_t(Triangles.size()) });
		Parent.push_back(UINT32_MAX);
		std::vector<uint32_t> open = { 0 };
		while (!open.empty() && !(cancel && *cancel))
		{
			const uint32_t at = open.back();
			open.pop_back();
			const uint32_t first = Nodes[at].First, count = Nodes[at].Count;
			FBox box, centres;
			for (uint32_t i = first; i < first + count; ++i)
			{
				const FBox b = Triangles[i].Bounds();
				box.Add(b);
				centres.Add(b.Lo + b.Hi);
			}
			SetBounds(Nodes[at], box);
			if (count <= 4)
			{
				for (uint32_t i = first; i < first + count; ++i) Leaf[i] = at;
				// [Karto] Count 0 marks an inner node, so an empty tree keeps one leaf that reads a harmless triangle.
				if (!count) Nodes[at].Count = 1;
				continue;
			}
			const FVec size = centres.Hi - centres.Lo;
			const int axis = size.X >= size.Y && size.X >= size.Z ? 0 : size.Y >= size.Z ? 1 : 2;
			uint32_t half = 0;
			if (size[axis] > 0.f)
			{
				constexpr int BinCount = 16;
				FBox bins[BinCount];
				uint32_t counts[BinCount] = {};
				auto binOf = [&](const FBox& b) { return std::clamp(int((b.Lo[axis] + b.Hi[axis] - centres.Lo[axis]) / size[axis] * BinCount), 0, BinCount - 1); };
				for (uint32_t i = first; i < first + count; ++i)
				{
					const FBox b = Triangles[i].Bounds();
					const int bin = binOf(b);
					bins[bin].Add(b);
					++counts[bin];
				}
				auto cost = [](const FBox& b, uint32_t n)
				{
					const FVec d = b.Hi - b.Lo;
					return n ? (d.X * d.Y + d.Y * d.Z + d.Z * d.X) * n : 0.f;
				};
				float right[BinCount] = {};
				FBox sum;
				uint32_t n = 0;
				for (int i = BinCount - 1; i > 0; --i)
				{
					sum.Add(bins[i]);
					right[i] = cost(sum, n += counts[i]);
				}
				sum = {};
				n = 0;
				float best = FLT_MAX;
				int split = 1;
				for (int i = 1; i < BinCount; ++i)
				{
					sum.Add(bins[i - 1]);
					const float c = cost(sum, n += counts[i - 1]) + right[i];
					if (c < best) { best = c; split = i; }
				}
				half = uint32_t(std::partition(Triangles.begin() + first, Triangles.begin() + first + count,
					[&](const FTriangle& t) { return binOf(t.Bounds()) < split; }) - (Triangles.begin() + first));
			}
			if (half == 0 || half == count) half = count / 2;
			const uint32_t child = uint32_t(Nodes.size());
			Nodes[at].First = child;
			Nodes[at].Count = 0;
			Nodes.push_back({ {}, first, {}, half });
			Nodes.push_back({ {}, first + half, {}, count - half });
			Parent.push_back(at);
			Parent.push_back(at);
			open.push_back(child);
			open.push_back(child + 1);
		}
		for (uint32_t i = 0; i < Triangles.size(); ++i) Where[Triangles[i].Ordinal] = i;
	}

	void FTree::Refit(uint32_t triangle, std::vector<uint32_t>& changed)
	{
		for (uint32_t at = Leaf[triangle]; at != UINT32_MAX; at = Parent[at])
		{
			auto& node = Nodes[at];
			FBox box;
			if (node.Count) for (uint32_t i = node.First; i < node.First + node.Count; ++i) box.Add(Triangles[i].Bounds());
			else
			{
				box.Add(BoundsOf(Nodes[node.First]));
				box.Add(BoundsOf(Nodes[node.First + 1]));
			}
			const FNode was = node;
			SetBounds(node, box);
			if (was.Lo == node.Lo && was.Hi == node.Hi) break;
			changed.push_back(at);
		}
	}

	template<class F> void FTree::Query(const FBox& box, F&& found) const
	{
		if (Nodes.empty() || Triangles.empty()) return;
		std::vector<uint32_t> stack = { 0 };
		while (!stack.empty())
		{
			const FNode& node = Nodes[stack.back()];
			stack.pop_back();
			if (!BoundsOf(node).Touches(box)) continue;
			if (!node.Count)
			{
				stack.push_back(node.First);
				stack.push_back(node.First + 1);
				continue;
			}
			for (uint32_t i = node.First; i < node.First + node.Count; ++i)
				if (Triangles[i].Surface != UINT32_MAX && Triangles[i].Bounds().Touches(box)) found(Triangles[i].Surface);
		}
	}

	FPoint NearestOnTriangle(const FPoint& p, const FPoint (&t)[3])
	{
		auto side = [](const FPoint& a, const FPoint& b, const FPoint& c) { return (b.U - a.U) * (c.V - a.V) - (b.V - a.V) * (c.U - a.U); };
		const float s0 = side(t[0], t[1], p), s1 = side(t[1], t[2], p), s2 = side(t[2], t[0], p);
		if ((s0 >= 0 && s1 >= 0 && s2 >= 0) || (s0 <= 0 && s1 <= 0 && s2 <= 0)) return p;
		FPoint best;
		float bestDistance = FLT_MAX;
		for (int i = 0; i < 3; ++i)
		{
			const FPoint a = t[i], b = t[(i + 1) % 3];
			const float du = b.U - a.U, dv = b.V - a.V, length = du * du + dv * dv;
			const float f = length > 0.f ? std::clamp(((p.U - a.U) * du + (p.V - a.V) * dv) / length, 0.f, 1.f) : 0.f;
			const FPoint q = { a.U + du * f, a.V + dv * f };
			const float distance = (q.U - p.U) * (q.U - p.U) + (q.V - p.V) * (q.V - p.V);
			if (distance < bestDistance)
			{
				bestDistance = distance;
				best = q;
			}
		}
		return best;
	}

	uint32_t PackNormal(const FVec& n)
	{
		const float s = std::fabs(n.X) + std::fabs(n.Y) + std::fabs(n.Z);
		float x = n.X / s, y = n.Y / s;
		if (n.Z < 0.f)
		{
			const float ox = x;
			x = (1.f - std::fabs(y)) * (ox >= 0.f ? 1.f : -1.f);
			y = (1.f - std::fabs(ox)) * (y >= 0.f ? 1.f : -1.f);
		}
		auto snorm = [](float f) { return uint32_t(uint16_t(int16_t(std::lround(std::clamp(f, -1.f, 1.f) * 32767.f)))); };
		return snorm(x) | snorm(y) << 16;
	}

	const uint32_t* TrianglesOf(const FSurface& s, const std::vector<uint32_t>& indices, const std::vector<uint32_t>* pooled)
	{
		return pooled ? pooled->data() : indices.data() + s.FirstIndex;
	}

	bool SurfaceNormal(const FGeometry& g, const uint32_t* tri, uint32_t count, FVec& normal)
	{
		normal = {};
		for (uint32_t i = 0; i + 2 < count; i += 3)
		{
			const FVec a = g.Positions[tri[i]];
			normal = normal + Cross(g.Positions[tri[i + 1]] - a, g.Positions[tri[i + 2]] - a);
		}
		const float length = std::sqrt(Dot(normal, normal));
		if (length < 1e-3f) return false;
		normal = normal * (1.f / length);
		return true;
	}

	void ListTexels(const FGeometry& g, const FSurface& s, const uint32_t* tri, const FRect& rect, std::vector<FTexel>& out)
	{
		struct FSample { float Distance = FLT_MAX; FVec At; };
		static thread_local std::vector<FSample> samples;
		FVec n;
		if (rect.Empty() || !SurfaceNormal(g, tri, s.IndexCount, n)) return;
		const int width = rect.X1 - rect.X0, height = rect.Y1 - rect.Y0;
		samples.assign(size_t(width) * height, {});
		constexpr float reach = 1.45f;
		for (uint32_t i = 0; i + 2 < s.IndexCount; i += 3)
		{
			const FPoint t[3] = { g.Coords[tri[i]], g.Coords[tri[i + 1]], g.Coords[tri[i + 2]] };
			const FVec a = g.Positions[tri[i]], e1 = g.Positions[tri[i + 1]] - a, e2 = g.Positions[tri[i + 2]] - a;
			const float area = (t[1].U - t[0].U) * (t[2].V - t[0].V) - (t[1].V - t[0].V) * (t[2].U - t[0].U);
			if (std::fabs(area) < 1e-6f) continue;
			const FPoint centre = { (t[0].U + t[1].U + t[2].U) / 3.f, (t[0].V + t[1].V + t[2].V) / 3.f };
			const int x0 = std::max(int(std::floor(std::min({ t[0].U, t[1].U, t[2].U }) - reach)), rect.X0);
			const int x1 = std::min(int(std::ceil(std::max({ t[0].U, t[1].U, t[2].U }) + reach)), rect.X1 - 1);
			const int y0 = std::max(int(std::floor(std::min({ t[0].V, t[1].V, t[2].V }) - reach)), rect.Y0);
			const int y1 = std::min(int(std::ceil(std::max({ t[0].V, t[1].V, t[2].V }) + reach)), rect.Y1 - 1);
			for (int y = y0; y <= y1; ++y)
			{
				for (int x = x0; x <= x1; ++x)
				{
					auto& sample = samples[size_t(y - rect.Y0) * width + (x - rect.X0)];
					if (sample.Distance == 0.f) continue;
					const FPoint p = { x + 0.5f, y + 0.5f };
					FPoint q = NearestOnTriangle(p, t);
					const float du = q.U - p.U, dv = q.V - p.V, distance = std::sqrt(du * du + dv * dv);
					if (distance > reach || distance >= sample.Distance) continue;
					if (distance > 0.f)
					{
						// [Karto] A point exactly on the edge lies in the next wall's plane, where its rays can slip through that wall.
						const float cu = centre.U - q.U, cv = centre.V - q.V, length = std::sqrt(cu * cu + cv * cv);
						const float inset = std::min(length * 0.5f, 0.5f / s.Texel);
						if (length > 0.f) q = { q.U + cu / length * inset, q.V + cv / length * inset };
					}
					const float b1 = ((q.U - t[0].U) * (t[2].V - t[0].V) - (q.V - t[0].V) * (t[2].U - t[0].U)) / area;
					const float b2 = ((t[1].U - t[0].U) * (q.V - t[0].V) - (t[1].V - t[0].V) * (q.U - t[0].U)) / area;
					sample = { distance, a + e1 * b1 + e2 * b2 + n * 0.25f };
				}
			}
		}
		const uint32_t normal = PackNormal(n);
		for (int y = 0; y < height; ++y)
			for (int x = 0; x < width; ++x)
			{
				const auto& sample = samples[size_t(y) * width + x];
				if (sample.Distance == FLT_MAX) continue;
				out.push_back({ sample.At.X, sample.At.Y, sample.At.Z, normal,
					uint32_t(s.X + rect.X0 + x) | uint32_t(s.Y + rect.Y0 + y) << 12 | uint32_t(s.Layer) << 24 });
			}
	}

	void FJob::Run()
	{
		Tree.Build(&Cancel);
		if (Cancel) return;
		TreeReady = true;
		std::vector<FTexel> chunk;
		auto send = [&]()
		{
			std::unique_lock<std::mutex> guard(Lock);
			Space.wait(guard, [&]() { return Cancel || Chunks.size() < QueuedChunks; });
			Chunks.push_back(std::move(chunk));
			chunk = {};
		};
		for (auto& s : Surfaces)
		{
			if (s.Layer < 0) continue;
			constexpr int rows = 64;
			for (int y = 0; y < s.Height; y += rows)
			{
				ListTexels(Geometry, s, TrianglesOf(s, Geometry.Indices, nullptr), { 0, y, s.Width, std::min(y + rows, s.Height) }, chunk);
				if (chunk.size() >= ChunkTexels) send();
				if (Cancel) return;
			}
		}
		if (!chunk.empty()) send();
		std::lock_guard<std::mutex> guard(Lock);
		Finished = true;
	}

	FVec PositionOf(const FState& st, uint32_t v, const FVec& base)
	{
		const uint32_t plane = st.VertexPlane[v];
		if (plane == BakedAONoPlane) return base;
		const float* h = &st.Heights[size_t(plane) * 4];
		return { base.X, (h[3] + h[0] * base.X + h[1] * base.Z) * h[2], base.Z };
	}

	bool MeasurePatch(FState& st, FSurface& s, const uint32_t* tri)
	{
		auto& g = st.Geometry;
		FVec n;
		if (!SurfaceNormal(g, tri, s.IndexCount, n)) return false;
		s.Flat = std::fabs(n.Y) > 0.1f;
		bool movable = false;
		if (!s.Flat)
		{
			const float length = std::sqrt(n.X * n.X + n.Z * n.Z);
			s.Axis = { n.Z / length, 0.f, -n.X / length };
			for (uint32_t v = s.FirstVertex; v < s.FirstVertex + s.VertexCount; ++v)
				movable |= st.VertexPlane[v] != BakedAONoPlane && st.Movable[st.VertexPlane[v] / 2];
		}
		FPoint lo = { FLT_MAX, FLT_MAX }, hi = { -FLT_MAX, -FLT_MAX };
		for (uint32_t v = s.FirstVertex; v < s.FirstVertex + s.VertexCount; ++v)
		{
			const FVec& p = g.Positions[v];
			const FPoint q = s.Flat ? FPoint{ p.X / s.Texel, p.Z / s.Texel } : FPoint{ (p.X * s.Axis.X + p.Z * s.Axis.Z) / s.Texel, p.Y / s.Texel };
			g.Coords[v] = q;
			lo = { std::min(lo.U, q.U), std::min(lo.V, q.V) };
			hi = { std::max(hi.U, q.U), std::max(hi.V, q.V) };
		}
		s.U0 = std::floor(lo.U) - 1.f;
		s.V0 = std::floor(lo.V) - 1.f;
		s.Width = int(std::floor(hi.U) + 2.f - s.U0);
		s.Height = int(std::floor(hi.V) + 2.f - s.V0);
		s.Stretched = movable && s.Height < MovableHeight + 2 && hi.V > lo.V;
		const float scale = s.Stretched ? MovableHeight / (hi.V - lo.V) : 1.f;
		if (s.Stretched) s.Height = MovableHeight + 2;
		for (uint32_t v = s.FirstVertex; v < s.FirstVertex + s.VertexCount; ++v)
		{
			auto& q = g.Coords[v];
			q.U -= s.U0;
			q.V = s.Stretched ? 1.f + (q.V - lo.V) * scale : q.V - s.V0;
		}
		return s.Width <= AtlasSize && s.Height <= AtlasSize;
	}

	void WriteCoords(const FState& st, const FSurface& s, FFlatVertex* vertices)
	{
		for (uint32_t i = 0; i < s.VertexCount; ++i)
		{
			const auto& q = st.Geometry.Coords[s.FirstVertex + i];
			vertices[i].lu = s.Layer < 0 ? 0.f : (s.X + q.U) / AtlasSize;
			vertices[i].lv = s.Layer < 0 ? 0.f : (s.Y + q.V) / AtlasSize;
			vertices[i].lindex = s.Layer < 0 ? -1.f : -2.f - s.Layer;
		}
	}

	bool Allocate(FState& st, FSurface& s)
	{
		const int w = (s.Width + 15) & ~15, h = (s.Height + 7) & ~7;
		auto& free = st.Free[{ w, h }];
		FShelf at;
		if (!free.empty())
		{
			at = free.back();
			free.pop_back();
		}
		else
		{
			auto shelf = st.Shelves.find(h);
			if (shelf == st.Shelves.end() || shelf->second.X + w > AtlasSize)
			{
				if (w > AtlasSize || st.PoolY + h > AtlasSize)
				{
					++st.NoSpace;
					s.Layer = -1;
					return false;
				}
				shelf = st.Shelves.insert_or_assign(h, FShelf{ 0, st.PoolY }).first;
				st.PoolY += h;
			}
			at = shelf->second;
			shelf->second.X += w;
		}
		s.X = at.X;
		s.Y = at.Y;
		s.Layer = st.Layers;
		s.AllocWidth = w;
		s.AllocHeight = h;
		return true;
	}

	void Release(FState& st, FSurface& s)
	{
		if (s.AllocWidth) st.Free[{ s.AllocWidth, s.AllocHeight }].push_back({ s.X, s.Y });
		s.AllocWidth = s.AllocHeight = 0;
		s.Layer = -1;
		s.Alive = false;
	}

	const uint32_t* IndicesOf(const FState& st, uint32_t index)
	{
		const auto& s = st.Surfaces[index];
		return TrianglesOf(s, st.Geometry.Indices, index >= st.BakedSurfaces ? &st.PoolIndices[index - st.BakedSurfaces] : nullptr);
	}

	FBox SurfaceBounds(const FState& st, const FSurface& s)
	{
		FBox box;
		for (uint32_t v = s.FirstVertex; v < s.FirstVertex + s.VertexCount; ++v) box.Add(st.Geometry.Positions[v]);
		return box;
	}

	FTriangle MakeTriangle(const FGeometry& g, const uint32_t* tri, uint32_t surface, bool occludes, uint32_t ordinal)
	{
		const FVec a = g.Positions[tri[0]];
		return { a, surface, g.Positions[tri[1]] - a, occludes, g.Positions[tri[2]] - a, ordinal };
	}

	void SyncTriangles(FState& st, uint32_t index)
	{
		auto& s = st.Surfaces[index];
		if (index >= st.BakedSurfaces)
		{
			st.PoolChanged = true;
			return;
		}
		for (uint32_t i = 0; i + 2 < s.IndexCount; i += 3)
		{
			const uint32_t at = st.Tree.Where[(s.FirstIndex + i) / 3];
			st.Tree.Triangles[at] = s.Alive ? MakeTriangle(st.Geometry, IndicesOf(st, index) + i, index, s.Occludes, (s.FirstIndex + i) / 3) :
				FTriangle{ { 1e9f, 1e9f, 1e9f }, UINT32_MAX, {}, 0, {}, (s.FirstIndex + i) / 3 };
			st.ChangedTriangles.push_back(at);
			st.Tree.Refit(at, st.ChangedNodes);
		}
	}

	void Enqueue(FState& st, uint32_t index, const FRect& rect)
	{
		auto& s = st.Surfaces[index];
		if (!s.Alive || s.Layer < 0 || rect.Empty()) return;
		s.Dirty.Add(rect);
		// [Karto] Starting over each time would never reach a large patch's last rows next to a constant mover.
		s.RowsLeft = s.Dirty.Y1 - s.Dirty.Y0;
		if (s.Queued) return;
		s.Queued = true;
		st.Queue.push_back(index);
	}

	void TouchSurface(FState& st, uint32_t index, const FBox& region)
	{
		const auto& s = st.Surfaces[index];
		if (!s.Alive || s.Layer < 0 || !s.Bounds.Touches(region)) return;
		FPoint lo, hi;
		if (s.Flat)
		{
			lo = { region.Lo.X, region.Lo.Z };
			hi = { region.Hi.X, region.Hi.Z };
		}
		else
		{
			const float a = region.Lo.X * s.Axis.X, b = region.Hi.X * s.Axis.X, c = region.Lo.Z * s.Axis.Z, d = region.Hi.Z * s.Axis.Z;
			lo = { std::min(a, b) + std::min(c, d), region.Lo.Y };
			hi = { std::max(a, b) + std::max(c, d), region.Hi.Y };
		}
		auto texel = [&](float at, float base, int limit) { return int(std::clamp(at / s.Texel - base, 0.f, float(limit))); };
		FRect rect = { texel(lo.U, s.U0, s.Width), 0, std::min(texel(hi.U, s.U0, s.Width) + 1, s.Width), s.Height };
		bool follows = s.Stretched;
		for (uint32_t v = s.FirstVertex; !s.Flat && v < s.FirstVertex + s.VertexCount; ++v) follows |= st.VertexPlane[v] != BakedAONoPlane;
		if (!follows)
		{
			rect.Y0 = texel(lo.V, s.V0, s.Height);
			rect.Y1 = std::min(texel(hi.V, s.V0, s.Height) + 1, s.Height);
		}
		Enqueue(st, index, rect);
	}

	void TouchRegions(FState& st)
	{
		if (st.Regions.empty()) return;
		for (auto& region : st.Regions)
		{
			const FVec r = { st.Radius, st.Radius, st.Radius };
			region.Lo = region.Lo - r;
			region.Hi = region.Hi + r;
		}
		auto volume = [](const FBox& b) { const FVec d = b.Hi - b.Lo; return d.X * d.Y * d.Z; };
		size_t kept = 0;
		for (const FBox region : st.Regions)
		{
			size_t i = 0;
			for (; i < kept; ++i)
			{
				FBox both = st.Regions[i];
				both.Add(region);
				if (volume(both) > volume(st.Regions[i]) + volume(region)) continue;
				st.Regions[i] = both;
				break;
			}
			if (i == kept) st.Regions[kept++] = region;
		}
		st.Regions.resize(kept);
		st.RegionCount += kept;
		std::vector<uint32_t> hits;
		for (const auto& region : st.Regions)
		{
			hits.clear();
			st.Tree.Query(region, [&](uint32_t s) { hits.push_back(s); });
			std::sort(hits.begin(), hits.end());
			hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
			for (uint32_t s : hits) TouchSurface(st, s, region);
		}
		for (uint32_t i = st.BakedSurfaces; i < st.Surfaces.size(); ++i)
			if (st.Surfaces[i].Alive)
				for (const auto& region : st.Regions) TouchSurface(st, i, region);
		st.Regions.clear();
	}

	void ApplyMoves(FState& st, const std::function<bool(uint32_t unit)>& seen)
	{
		std::vector<uint32_t> surfaces;
		size_t waiting = 0;
		for (uint32_t plane : st.MovedPlanes)
		{
			if (!seen(plane / 2))
			{
				st.MovedPlanes[waiting++] = plane;
				continue;
			}
			st.PlaneMoved[plane] = 0;
			auto& list = st.PlaneSurfaces[plane];
			surfaces.insert(surfaces.end(), list.begin(), list.end());
		}
		st.MovedPlanes.resize(waiting);
		std::sort(surfaces.begin(), surfaces.end());
		surfaces.erase(std::unique(surfaces.begin(), surfaces.end()), surfaces.end());
		for (uint32_t index : surfaces)
		{
			auto& s = st.Surfaces[index];
			if (!s.Alive) continue;
			bool moved = false;
			for (uint32_t v = s.FirstVertex; v < s.FirstVertex + s.VertexCount; ++v)
			{
				const FVec p = PositionOf(st, v, st.Geometry.Positions[v]);
				moved |= !(p == st.Geometry.Positions[v]);
				st.Geometry.Positions[v] = p;
			}
			if (!moved) continue;
			FBox region = s.Bounds;
			s.Bounds = SurfaceBounds(st, s);
			region.Add(s.Bounds);
			if (!region.Empty()) st.Regions.push_back(region);
			SyncTriangles(st, index);
			++st.Moves;
		}
	}

	void BuildPoolTree(FState& st)
	{
		st.Pool.Triangles.clear();
		for (uint32_t i = st.BakedSurfaces; i < st.Surfaces.size(); ++i)
		{
			const auto& s = st.Surfaces[i];
			if (!s.Alive || !s.Occludes) continue;
			const uint32_t* tri = IndicesOf(st, i);
			for (uint32_t k = 0; k + 2 < s.IndexCount && st.Pool.Triangles.size() < PoolTriangles; k += 3)
				st.Pool.Triangles.push_back(MakeTriangle(st.Geometry, tri + k, i, true, uint32_t(st.Pool.Triangles.size())));
		}
		st.Pool.Build(nullptr);
	}

	void SortUnique(std::vector<uint32_t>& v)
	{
		std::sort(v.begin(), v.end());
		v.erase(std::unique(v.begin(), v.end()), v.end());
	}
}

void CancelBakedAO()
{
	State.reset();
}

bool LayOutBakedAO(std::vector<FFlatVertex>& vertices, const FBakedAOLevel& level)
{
	CancelBakedAO();
	auto state = std::make_unique<FState>();
	auto& st = *state;
	st.StartedMS = I_msTime();
	st.Texel = std::clamp(float(r_bakedao_texel), 2.f, 64.f);
	st.Radius = std::max(float(gl_ssao_radius), 1.f);
	st.BakedSurfaces = uint32_t(level.Surfaces.size());
	st.BakedVertices = uint32_t(vertices.size());
	st.Movable = level.Movable;
	auto& g = st.Geometry;
	g.Indices = *level.Indices;
	g.Positions.resize(vertices.size() + level.PoolVertices);
	g.Coords.resize(g.Positions.size());
	st.VertexPlane.assign(g.Positions.size(), BakedAONoPlane);
	st.Surfaces.resize(level.Surfaces.size() + level.PoolSurfaces);
	st.PoolIndices.resize(level.PoolSurfaces);
	st.PlaneSurfaces.resize(level.PlaneCount);
	st.PlaneMoved.assign(level.PlaneCount, 0);
	st.Heights.resize(level.PlaneCount * 4);
	for (size_t p = 0; p < level.PlaneCount; ++p) memcpy(&st.Heights[p * 4], level.PlaneHeights + p * level.HeightStride, 4 * sizeof(float));
	for (size_t v = 0; v < vertices.size(); ++v)
	{
		g.Positions[v] = { vertices[v].x, vertices[v].z, vertices[v].y };
		st.VertexPlane[v] = level.VertexRefs[v * 4];
	}
	std::vector<uint32_t> order;
	for (uint32_t i = 0; i < level.Surfaces.size(); ++i)
	{
		const auto& in = level.Surfaces[i];
		auto& s = st.Surfaces[i];
		s.FirstIndex = in.FirstIndex;
		s.IndexCount = in.IndexCount;
		s.FirstVertex = in.FirstVertex;
		s.VertexCount = in.VertexCount;
		s.Occludes = in.Occludes;
		s.Unit = in.Unit;
		s.Texel = st.Texel;
		s.Alive = true;
		for (uint32_t v = s.FirstVertex; v < s.FirstVertex + s.VertexCount; ++v)
		{
			if (in.Plane != BakedAONoPlane) st.VertexPlane[v] = in.Plane;
			const uint32_t plane = st.VertexPlane[v];
			if (plane == BakedAONoPlane) continue;
			auto& list = st.PlaneSurfaces[plane];
			if (list.empty() || list.back() != i) list.push_back(i);
		}
		s.Bounds = SurfaceBounds(st, s);
		if (MeasurePatch(st, s, g.Indices.data() + s.FirstIndex)) order.push_back(i);
	}
	constexpr uint64_t budget = uint64_t(LayerBudget) * AtlasSize * AtlasSize / 100 * 92;
	uint64_t area = 0;
	auto areaOf = [&](uint32_t i) { return uint64_t(st.Surfaces[i].Width) * st.Surfaces[i].Height; };
	for (uint32_t i : order) area += areaOf(i);
	for (uint64_t smallest = 16384; area > budget && smallest >= 64; smallest /= 4)
	{
		std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return areaOf(a) != areaOf(b) ? areaOf(a) > areaOf(b) : a < b; });
		for (size_t k = 0; k < order.size() && area > budget && areaOf(order[k]) >= smallest; ++k)
		{
			auto& s = st.Surfaces[order[k]];
			area -= areaOf(order[k]);
			s.Texel *= 2.f;
			MeasurePatch(st, s, g.Indices.data() + s.FirstIndex);
			area += areaOf(order[k]);
			++st.Coarse;
		}
	}
	std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return st.Surfaces[a].Height > st.Surfaces[b].Height; });
	int x = 0, y = 0, shelf = 0, layer = 0;
	for (uint32_t i : order)
	{
		auto& s = st.Surfaces[i];
		if (x + s.Width > AtlasSize)
		{
			x = 0;
			y += shelf;
			shelf = 0;
		}
		if (y + s.Height > AtlasSize)
		{
			x = y = shelf = 0;
			++layer;
		}
		shelf = std::max(shelf, s.Height);
		s.X = x;
		s.Y = y;
		s.Layer = layer;
		x += s.Width;
	}
	st.Layers = layer + 1;
	if (order.empty() || st.Layers + 1 > MaxLayers)
	{
		Printf("Baked AO: %d layers needed, %d allowed; SSAO stays active.\n", st.Layers + 1, MaxLayers);
		return false;
	}
	if (!screen->CreateBakedAO(AtlasSize, st.Layers + 1)) return false;
	st.CreatedFrame = screen->FrameTime;
	for (uint32_t i = 0; i < st.BakedSurfaces; ++i) WriteCoords(st, st.Surfaces[i], &vertices[st.Surfaces[i].FirstVertex]);

	st.Job = std::make_unique<FJob>();
	auto& job = *st.Job;
	job.Geometry = g;
	job.Surfaces.assign(st.Surfaces.begin(), st.Surfaces.begin() + st.BakedSurfaces);
	job.Tree.Triangles.resize(g.Indices.size() / 3);
	for (uint32_t k = 0; k < job.Tree.Triangles.size(); ++k) job.Tree.Triangles[k] = { { 1e9f, 1e9f, 1e9f }, UINT32_MAX, {}, 0, {}, k };
	for (uint32_t i = 0; i < st.BakedSurfaces; ++i)
	{
		const auto& s = st.Surfaces[i];
		for (uint32_t k = 0; k + 2 < s.IndexCount; k += 3)
		{
			const uint32_t ordinal = (s.FirstIndex + k) / 3;
			job.Tree.Triangles[ordinal] = MakeTriangle(g, &g.Indices[s.FirstIndex + k], i, s.Occludes, ordinal);
		}
	}
	job.Thread = std::thread([&job]() { job.Run(); });
	State = std::move(state);
	return true;
}

void MoveBakedAOPlane(uint32_t plane, const float height[4])
{
	if (!State || plane >= State->PlaneMoved.size()) return;
	auto& st = *State;
	float* h = &st.Heights[size_t(plane) * 4];
	if (memcmp(h, height, 4 * sizeof(float)) == 0) return;
	memcpy(h, height, 4 * sizeof(float));
	if (st.PlaneMoved[plane]) return;
	st.PlaneMoved[plane] = 1;
	st.MovedPlanes.push_back(plane);
}

void ReplaceBakedAOUnit(const std::vector<uint32_t>& previous, uint32_t surfaceBase, uint32_t vertexBase, std::vector<FFlatVertex>& vertices,
	const std::vector<uint32_t>& refs, const std::vector<uint32_t>& indices, const std::vector<FBakedAOSurface>& surfaces)
{
	if (!State) return;
	auto& st = *State;
	auto& g = st.Geometry;
	struct FOld { uint32_t Index; FSurface Surface; std::vector<FVec> Positions; std::vector<FPoint> Coords; bool Taken = false, Pooled = false; };
	std::vector<FOld> olds;
	std::vector<uint32_t> bakedOlds;
	bool changed = false;
	for (uint32_t index : previous)
	{
		auto& s = st.Surfaces[index];
		if (!s.Alive) continue;
		FOld old;
		old.Index = index;
		old.Surface = s;
		old.Pooled = index >= st.BakedSurfaces;
		old.Positions.assign(g.Positions.begin() + s.FirstVertex, g.Positions.begin() + s.FirstVertex + s.VertexCount);
		old.Coords.assign(g.Coords.begin() + s.FirstVertex, g.Coords.begin() + s.FirstVertex + s.VertexCount);
		olds.push_back(std::move(old));
		s.Alive = false;
		if (index < st.BakedSurfaces) bakedOlds.push_back(index);
		else s.AllocWidth = s.AllocHeight = 0;
	}
	for (uint32_t i = 0; i < surfaces.size(); ++i)
	{
		const auto& in = surfaces[i];
		const uint32_t index = surfaceBase + i;
		auto& s = st.Surfaces[index];
		if (s.AllocWidth) Release(st, s);
		const bool queued = s.Queued;
		s = {};
		s.Queued = queued;
		s.IndexCount = in.IndexCount;
		s.FirstVertex = vertexBase + in.FirstVertex;
		s.VertexCount = in.VertexCount;
		s.Occludes = in.Occludes;
		s.Unit = in.Unit;
		s.Texel = st.Texel;
		s.Alive = true;
		st.PoolIndices[index - st.BakedSurfaces].assign(indices.begin() + in.FirstIndex, indices.begin() + in.FirstIndex + in.IndexCount);
		for (uint32_t v = 0; v < in.VertexCount; ++v)
		{
			const auto& vertex = vertices[in.FirstVertex + v];
			const uint32_t plane = in.Plane != BakedAONoPlane ? in.Plane : refs[size_t(in.FirstVertex + v) * 4];
			g.Positions[s.FirstVertex + v] = { vertex.x, vertex.z, vertex.y };
			st.VertexPlane[s.FirstVertex + v] = plane;
			if (plane == BakedAONoPlane) continue;
			auto& list = st.PlaneSurfaces[plane];
			if (std::find(list.begin(), list.end(), index) == list.end()) list.push_back(index);
		}
		s.Bounds = SurfaceBounds(st, s);
		const FVec* positions = &g.Positions[s.FirstVertex];
		auto same = std::find_if(olds.begin(), olds.end(), [&](const FOld& old)
		{
			return !old.Taken && old.Surface.Layer >= 0 && old.Positions.size() == s.VertexCount && std::equal(old.Positions.begin(), old.Positions.end(), positions);
		});
		if (same != olds.end())
		{
			const auto& from = same->Surface;
			same->Taken = true;
			changed |= same->Index != index || same->Surface.FirstVertex != s.FirstVertex || same->Surface.Occludes != s.Occludes;
			s.Axis = from.Axis;
			s.X = from.X; s.Y = from.Y; s.Layer = from.Layer;
			s.Width = from.Width; s.Height = from.Height;
			s.AllocWidth = from.AllocWidth; s.AllocHeight = from.AllocHeight;
			s.U0 = from.U0; s.V0 = from.V0; s.Texel = from.Texel;
			s.Flat = from.Flat; s.Stretched = from.Stretched;
			std::copy(same->Coords.begin(), same->Coords.end(), g.Coords.begin() + s.FirstVertex);
			Enqueue(st, index, from.Dirty);
			++st.Reused;
		}
		else if (changed = true; MeasurePatch(st, s, IndicesOf(st, index)))
		{
			auto fits = std::find_if(olds.begin(), olds.end(), [&](const FOld& old)
			{
				return !old.Taken && old.Surface.AllocWidth == ((s.Width + 15) & ~15) && old.Surface.AllocHeight == ((s.Height + 7) & ~7);
			});
			if (fits != olds.end())
			{
				fits->Taken = true;
				s.X = fits->Surface.X; s.Y = fits->Surface.Y; s.Layer = fits->Surface.Layer;
				s.AllocWidth = fits->Surface.AllocWidth; s.AllocHeight = fits->Surface.AllocHeight;
				st.Regions.push_back(fits->Surface.Bounds);
			}
			else Allocate(st, s);
			if (s.Layer >= 0) st.Urgent.push_back(index);
			st.Regions.push_back(s.Bounds);
		}
		WriteCoords(st, s, &vertices[in.FirstVertex]);
	}
	for (auto& old : olds)
	{
		if (old.Taken) continue;
		changed = true;
		if (old.Pooled && old.Surface.AllocWidth) st.Free[{ old.Surface.AllocWidth, old.Surface.AllocHeight }].push_back({ old.Surface.X, old.Surface.Y });
		if (!old.Surface.Bounds.Empty()) st.Regions.push_back(old.Surface.Bounds);
	}
	if (st.TreeUploaded) for (uint32_t index : bakedOlds) SyncTriangles(st, index);
	st.PoolChanged |= changed;
	++st.Replaced;
}

void ReleaseBakedAOPool()
{
	if (!State) return;
	for (uint32_t i = State->BakedSurfaces; i < State->Surfaces.size(); ++i)
		if (State->Surfaces[i].Alive) Release(*State, State->Surfaces[i]);
	State->PoolChanged = true;
}

void RestoreBakedAOUnit(const std::vector<uint32_t>& pooled, const std::vector<uint32_t>& baked)
{
	if (!State) return;
	auto& st = *State;
	for (uint32_t index : pooled)
	{
		auto& s = st.Surfaces[index];
		if (!s.Alive) continue;
		st.Regions.push_back(s.Bounds);
		Release(st, s);
	}
	for (uint32_t index : baked)
	{
		auto& s = st.Surfaces[index];
		s.Alive = true;
		for (uint32_t v = s.FirstVertex; v < s.FirstVertex + s.VertexCount; ++v) st.Geometry.Positions[v] = PositionOf(st, v, st.Geometry.Positions[v]);
		s.Bounds = SurfaceBounds(st, s);
		if (st.TreeUploaded) SyncTriangles(st, index);
		if (!s.Bounds.Empty()) st.Regions.push_back(s.Bounds);
	}
	st.PoolChanged = true;
}

void UpdateBakedAO(const std::function<bool(uint32_t unit)>& seen)
{
	if (!State || State->Failed) return;
	auto& st = *State;
	const uint64_t started = I_nsTime();
	FBakedAOTrace trace;
	if (!st.TreeUploaded)
	{
		if (!st.Job->TreeReady) return;
		st.Tree = std::move(st.Job->Tree);
		for (uint32_t i = 0; i < st.BakedSurfaces; ++i)
			if (!st.Surfaces[i].Alive || !(st.Surfaces[i].Bounds.Lo == st.Job->Surfaces[i].Bounds.Lo && st.Surfaces[i].Bounds.Hi == st.Job->Surfaces[i].Bounds.Hi))
				SyncTriangles(st, i);
		st.ChangedNodes.clear();
		st.ChangedTriangles.clear();
		trace.Nodes = st.Tree.Nodes.data();
		trace.NodeCount = uint32_t(st.Tree.Nodes.size());
		trace.Triangles = st.Tree.Triangles.data();
		trace.TriangleCount = uint32_t(st.Tree.Triangles.size());
		trace.PoolNodes = PoolNodes;
		trace.PoolTriangles = PoolTriangles;
		st.TreeUploaded = st.PoolChanged = true;
	}
	uint64_t lap = started;
	auto stage = [&](int i) { const uint64_t now = I_nsTime(); st.StageNS[i] += now - lap; lap = now; };
	if (!st.MovedPlanes.empty()) ApplyMoves(st, seen);
	stage(0);
	TouchRegions(st);
	stage(1);

	const uint32_t poolNode = uint32_t(st.Tree.Nodes.size()), poolTriangle = uint32_t(st.Tree.Triangles.size());
	if (st.PoolChanged)
	{
		BuildPoolTree(st);
		for (auto& node : st.Pool.Nodes) node.First += node.Count ? poolTriangle : poolNode;
		trace.Writes.push_back({ false, poolNode * sizeof(FNode), st.Pool.Nodes.size() * sizeof(FNode), st.Pool.Nodes.data() });
		if (!st.Pool.Triangles.empty())
			trace.Writes.push_back({ true, poolTriangle * sizeof(FTriangle), st.Pool.Triangles.size() * sizeof(FTriangle), st.Pool.Triangles.data() });
		st.PoolChanged = false;
	}
	SortUnique(st.ChangedNodes);
	SortUnique(st.ChangedTriangles);
	auto send = [&](const std::vector<uint32_t>& changed, bool triangles, const void* data, size_t stride)
	{
		for (size_t i = 0; i < changed.size();)
		{
			size_t end = i + 1;
			while (end < changed.size() && changed[end] == changed[end - 1] + 1) ++end;
			trace.Writes.push_back({ triangles, changed[i] * stride, (end - i) * stride, static_cast<const uint8_t*>(data) + changed[i] * stride });
			i = end;
		}
	};
	send(st.ChangedNodes, false, st.Tree.Nodes.data(), sizeof(FNode));
	send(st.ChangedTriangles, true, st.Tree.Triangles.data(), sizeof(FTriangle));

	stage(2);
	std::vector<FTexel> texels;
	if (st.Job)
	{
		std::vector<std::vector<FTexel>> chunks;
		bool finished = false;
		{
			std::lock_guard<std::mutex> guard(st.Job->Lock);
			size_t taken = 0;
			while (!st.Job->Chunks.empty() && taken < size_t(std::max(1, *r_bakedao_texelsperframe)))
			{
				taken += st.Job->Chunks.front().size();
				chunks.push_back(std::move(st.Job->Chunks.front()));
				st.Job->Chunks.pop_front();
			}
			finished = st.Job->Finished && st.Job->Chunks.empty();
		}
		st.Job->Space.notify_one();
		for (auto& chunk : chunks) texels.insert(texels.end(), chunk.begin(), chunk.end());
		st.BakeTexels += texels.size();
		if (finished)
		{
			st.Job.reset();
			st.Baked = true;
			st.BakeMS = I_msTime() - st.StartedMS;
			DPrintf(DMSG_NOTIFY, "Baked AO: %llu texels, %d MB, %.2f s\n", (unsigned long long)st.BakeTexels, (st.Layers + 1) * 16, st.BakeMS / 1000.);
		}
	}
	const size_t baked = texels.size();
	if (st.Baked)
	{
		size_t done = 0;
		while (done < st.Urgent.size() && texels.size() < UrgentTexels)
		{
			const uint32_t index = st.Urgent[done++];
			auto& s = st.Surfaces[index];
			if (!s.Alive || s.Layer < 0) continue;
			ListTexels(st.Geometry, s, IndicesOf(st, index), { 0, 0, s.Width, s.Height }, texels);
			s.Dirty = {};
			s.RowsLeft = 0;
		}
		st.Urgent.erase(st.Urgent.begin(), st.Urgent.begin() + done);
		st.MaxQueue = std::max<uint64_t>(st.MaxQueue, st.Queue.size());
		const size_t limit = texels.size() + size_t(std::max(1, *r_bakedao_updatetexels));
		for (size_t checks = std::min(st.Queue.size(), QueueChecks); checks && texels.size() < limit; --checks)
		{
			const uint32_t index = st.Queue.front();
			st.Queue.pop_front();
			auto& s = st.Surfaces[index];
			const bool live = s.Alive && s.Layer >= 0 && !s.Dirty.Empty();
			if (live && !seen(s.Unit))
			{
				st.Queue.push_back(index);
				continue;
			}
			const int width = std::max(s.Dirty.X1 - s.Dirty.X0, 1);
			while (live && s.RowsLeft > 0 && texels.size() < limit)
			{
				if (s.Cursor < s.Dirty.Y0 || s.Cursor >= s.Dirty.Y1) s.Cursor = s.Dirty.Y0;
				FRect rect = s.Dirty;
				rect.Y0 = s.Cursor;
				rect.Y1 = std::min({ rect.Y1, rect.Y0 + s.RowsLeft, rect.Y0 + std::max(int(limit - texels.size()) / width, 1) });
				ListTexels(st.Geometry, s, IndicesOf(st, index), rect, texels);
				s.RowsLeft -= rect.Y1 - rect.Y0;
				s.Cursor = rect.Y1;
			}
			if (live && s.RowsLeft > 0)
			{
				st.Queue.push_back(index);
				continue;
			}
			s.Dirty = {};
			s.RowsLeft = 0;
			s.Queued = false;
		}
		st.UpdateTexels += texels.size() - baked;
	}
	if (trace.Nodes || !trace.Writes.empty() || !texels.empty())
	{
		trace.PoolRoot = poolNode;
		trace.Texels = texels.data();
		trace.TexelCount = uint32_t(texels.size());
		trace.Radius = st.Radius;
		trace.Strength = gl_ssao_strength;
		trace.Exponent = gl_ssao_exponent;
		trace.Bias = std::clamp(float(gl_ssao_bias), 0.f, 0.9f);
		lap = I_nsTime();
		if (!screen->TraceBakedAO(trace)) st.Failed = true;
		stage(3);
		if (st.Baked && baked == 0)
		{
			const uint64_t ns = I_nsTime() - started;
			++st.UpdateFrames;
			st.UpdateNS += ns;
			st.MaxUpdateNS = std::max(st.MaxUpdateNS, ns);
		}
	}
	st.ChangedNodes.clear();
	st.ChangedTriangles.clear();
}

bool IsBakedAOReady()
{
	return State && State->Baked && !State->Failed && screen->FrameTime != State->CreatedFrame;
}

void PrintBakedAOStats()
{
	if (!State)
	{
		Printf("BAKEDAO none\n");
		return;
	}
	const auto& st = *State;
	uint32_t pooled = 0, bare = 0;
	for (uint32_t i = st.BakedSurfaces; i < st.Surfaces.size(); ++i)
	{
		pooled += st.Surfaces[i].Alive;
		bare += st.Surfaces[i].Alive && st.Surfaces[i].Layer < 0;
	}
	Printf("BAKEDAO ready=%d failed=%d surfaces=%u triangles=%zu texels=%llu mb=%d bake_ms=%llu pooled=%u pooled_bare=%u pool_triangles=%zu coarse=%llu\n", int(IsBakedAOReady()),
		int(st.Failed), st.BakedSurfaces, st.Tree.Triangles.size(), (unsigned long long)st.BakeTexels, (st.Layers + 1) * 16, (unsigned long long)st.BakeMS,
		pooled, bare, st.Pool.Triangles.size(), (unsigned long long)st.Coarse);
	Printf("BAKEDAOUPDATE frames=%llu us_avg=%.1f us_max=%.1f texels=%llu moved_surfaces=%llu replaced_units=%llu reused=%llu no_space=%llu queue=%zu max_queue=%llu\n",
		(unsigned long long)st.UpdateFrames, st.UpdateFrames ? st.UpdateNS / 1000. / st.UpdateFrames : 0., st.MaxUpdateNS / 1000., (unsigned long long)st.UpdateTexels,
		(unsigned long long)st.Moves, (unsigned long long)st.Replaced, (unsigned long long)st.Reused, (unsigned long long)st.NoSpace, st.Queue.size(),
		(unsigned long long)st.MaxQueue);
	Printf("BAKEDAOSTAGES moves_ms=%.1f regions_ms=%.1f tree_ms=%.1f upload_ms=%.1f total_ms=%.1f regions=%llu\n", st.StageNS[0] / 1e6, st.StageNS[1] / 1e6,
		st.StageNS[2] / 1e6, st.StageNS[3] / 1e6, st.UpdateNS / 1e6, (unsigned long long)st.RegionCount);
}
