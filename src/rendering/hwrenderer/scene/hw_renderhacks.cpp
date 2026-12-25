/*
** hw_renderhacks.cpp
**
** Handles missing upper and lower textures and self referencing sector hacks
**
**---------------------------------------------------------------------------
**
** Copyright 2000-2016 Christoph Oelckers
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
*/

#include <cfloat>
#include "a_sharedglobal.h"
#include "a_dynlight.h"
#include "r_utility.h"
#include "r_sky.h"
#include "g_levellocals.h"
#include "a_dynlight.h"
#include "texturemanager.h"

#include "hw_drawinfo.h"
#include "hw_drawstructs.h"
#include "hw_clock.h"
#include "hw_dynlightdata.h"
#include "flatvertices.h"
#include "hw_lightbuffer.h"
#include "hwrenderer/scene/hw_portal.h"
#include "hw_fakeflat.h"
#include "hw_walldispatcher.h"
#include "c_cvars.h"
#include "c_dispatch.h"
#include <deque>
#include <vector>
#include <atomic>

CVAR(Bool, r_fillvertexcache, true, 0)
CVAR(Bool, r_missinghackcache, true, 0)
CVAR(Bool, r_missinghackcache_verify, false, 0)
CVAR(Bool, r_floodonepass, true, 0)
CVAR(Bool, r_sectionlights, true, 0)

extern std::atomic<bool> TicWorkerBusy;
extern std::atomic<uint32_t> WorldTicSerial;
uint64_t MissingHackStats[5];

namespace
{
	struct FMissingSearchEntry
	{
		uint32_t Planez = 0, Epoch = 0;
		int Next = -1;
		bool Ok = false, Stored = false;
		std::vector<subsector_t*> Handled;
		std::vector<std::pair<sector_t*, uint64_t>> Sectors;
		struct FSide { side_t* Side; int Top, Bottom; };
		std::vector<FSide> Sides;
	};

	struct FMissingDeps
	{
		std::vector<sector_t*> Sectors;
		std::vector<side_t*> Sides;
	};

	FLevelLocals* MissingHackLevel = nullptr;
	int MissingHackStartTime = 0;
	uint32_t MissingHackPass = 0, MissingDepPass = 0;
	int MissingHackMapTime = 0;
	bool MissingHackPassBusy = false;
	uint32_t MissingHackEpoch = 0, MissingHackTicSerial = 0;
	std::vector<uint64_t> SectorPrints;
	std::vector<uint32_t> SectorPrintPass, SectorPrintEpoch, SectorDepPass, SideDepPass;
	std::deque<FMissingSearchEntry> MissingSearches;
	std::vector<int> MissingSearchSlots[4][4];	// [Karto] kind, area; then by subsector, -1 when never searched
	FMissingDeps* MissingDeps = nullptr;
	std::vector<uint32_t> EntryStamp[2], EntryIndex[2];
	uint32_t EntryPass[2];
	const void* EntryOwner[2];

	template<class T> int FindMissingEntry(int which, const T& list, subsector_t* sub)
	{
		auto scan = [&]()
		{
			for (unsigned i = 0; i < list.Size(); i++) if (list[i].sub == sub) return int(i);
			return -1;
		};
		auto& stamps = EntryStamp[which];
		if (!r_missinghackcache || EntryOwner[which] != &list || unsigned(sub->Index()) >= stamps.size()) return scan();
		int found = -1;
		if (stamps[sub->Index()] == EntryPass[which])
		{
			const unsigned index = EntryIndex[which][sub->Index()];
			found = index < list.Size() && list[index].sub == sub ? int(index) : scan();
		}
		if (r_missinghackcache_verify && found != scan()) ++MissingHackStats[4];
		return found;
	}

	void NoteMissingEntry(int which, const void* list, subsector_t* sub, unsigned index)
	{
		if (!r_missinghackcache || EntryOwner[which] != list || sub->Index() >= int(EntryStamp[which].size())) return;
		EntryStamp[which][sub->Index()] = EntryPass[which];
		EntryIndex[which][sub->Index()] = index;
	}

	void BeginMissingEntries(int which, const void* list, FLevelLocals* level)
	{
		EntryOwner[which] = list;
		if (EntryStamp[which].size() != level->subsectors.Size())
		{
			EntryStamp[which].assign(level->subsectors.Size(), 0);
			EntryIndex[which].assign(level->subsectors.Size(), 0);
			EntryPass[which] = 0;
		}
		if (++EntryPass[which] == 0)
		{
			std::fill(EntryStamp[which].begin(), EntryStamp[which].end(), 0);
			EntryPass[which] = 1;
		}
	}

	void NoteDepSector(sector_t* sec)
	{
		if (!MissingDeps) return;
		auto& pass = SectorDepPass[sec->Index()];
		if (pass == MissingDepPass) return;
		pass = MissingDepPass;
		MissingDeps->Sectors.push_back(sec);
	}

	void NoteDepSide(side_t* side)
	{
		if (!MissingDeps) return;
		auto& pass = SideDepPass[side->Index()];
		if (pass == MissingDepPass) return;
		pass = MissingDepPass;
		MissingDeps->Sides.push_back(side);
	}

	uint64_t HashSectorPlanes(uint64_t hash, const sector_t* sec)
	{
		for (const secplane_t* plane : { &sec->floorplane, &sec->ceilingplane })
		{
			hash = MissingHackHash(hash, &plane->normal, sizeof(plane->normal));
			hash = MissingHackHash(hash, &plane->D, sizeof(plane->D));
			hash = MissingHackHash(hash, &plane->negiC, sizeof(plane->negiC));
		}
		for (int which : { sector_t::floor, sector_t::ceiling })
		{
			const double texz = sec->planes[which].TexZ;
			const int texture = sec->planes[which].Texture.GetIndex();
			hash = MissingHackHash(hash, &texz, sizeof(texz));
			hash = MissingHackHash(hash, &texture, sizeof(texture));
		}
		return hash;
	}

	bool PlanesInterpolated(sector_t* sec)
	{
		return sec->interpolations[sector_t::CeilingMove].ForceGet() || sec->interpolations[sector_t::FloorMove].ForceGet();
	}

	uint64_t ComputeSectorPrint(const sector_t* sec)
	{
		uint64_t hash = HashSectorPlanes(14695981039346656037ull, sec);
		const sector_t* heightsec = sec->heightsec;
		// [Karto] hw_FakeFlat swaps in the control sector's planes; which ones depends on the view's area, part of every key.
		if (heightsec != nullptr && heightsec != sec)
		{
			hash = HashSectorPlanes(hash, heightsec);
			hash = MissingHackHash(hash, &heightsec->MoreFlags, sizeof(heightsec->MoreFlags));
		}
		const unsigned ffloors = sec->e->XFloor.ffloors.Size();
		hash = MissingHackHash(hash, &sec->MoreFlags, sizeof(sec->MoreFlags));
		hash = MissingHackHash(hash, &heightsec, sizeof(heightsec));
		hash = MissingHackHash(hash, &sec->transdoor, sizeof(sec->transdoor));
		hash = MissingHackHash(hash, &sec->transdoorheight, sizeof(sec->transdoorheight));
		return MissingHackHash(hash, &ffloors, sizeof(ffloors));
	}
}

uint64_t MissingHackHash(uint64_t hash, const void* data, size_t size)
{
	auto bytes = static_cast<const uint8_t*>(data);
	size_t i = 0;
	for (; i + 8 <= size; i += 8)
	{
		uint64_t word;
		memcpy(&word, bytes + i, 8);
		hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
		hash ^= hash >> 29;
	}
	for (; i < size; ++i) hash = (hash ^ bytes[i]) * 1099511628211ull;
	return hash;
}

void MissingHackNewPass(FLevelLocals* level)
{
	if (MissingHackLevel != level || MissingHackStartTime != level->starttime || SectorPrints.size() != level->sectors.Size() ||
		SideDepPass.size() != level->sides.Size())
	{
		MissingHackLevel = level;
		MissingHackStartTime = level->starttime;
		MissingSearches.clear();
		for (auto& areas : MissingSearchSlots) for (auto& slots : areas) slots.clear();
		SectorPrints.assign(level->sectors.Size(), 0);
		SectorPrintPass.assign(level->sectors.Size(), 0);
		SectorPrintEpoch.assign(level->sectors.Size(), 0);
		SectorDepPass.assign(level->sectors.Size(), 0);
		SideDepPass.assign(level->sides.Size(), 0);
		MissingHackPass = MissingDepPass = 0;
		MissingHackPassBusy = true;
	}
	if (++MissingHackPass == 0)
	{
		std::fill(SectorPrintPass.begin(), SectorPrintPass.end(), 0);
		MissingHackPass = 1;
	}
	MissingHackMapTime = level->maptime;
	const bool busy = TicWorkerBusy.load(std::memory_order_acquire);
	const uint32_t serial = WorldTicSerial;
	// [Karto] Not on every busy frame: on weak PCs the worker is busy most of the time.
	if ((busy != MissingHackPassBusy || serial != MissingHackTicSerial) && ++MissingHackEpoch == 0) MissingHackEpoch = 1;
	MissingHackTicSerial = serial;
	MissingHackPassBusy = busy;
}

// [Karto] A worker tic may move sectors while the frame reads them; a result is only kept when no tic ran since the pass
// began, so its fingerprints and its output come from the same values.
bool MissingHackCanStore()
{
	return !MissingHackPassBusy && !TicWorkerBusy.load(std::memory_order_acquire) && MissingHackLevel && MissingHackLevel->maptime == MissingHackMapTime;
}

uint64_t MissingHackSectorPrint(sector_t* sec)
{
	const int index = sec->Index();
	if (SectorPrintEpoch[index] != MissingHackEpoch && SectorPrintPass[index] != MissingHackPass)
	{
		SectorPrintPass[index] = MissingHackPass;
		SectorPrints[index] = ComputeSectorPrint(sec);
		if (!PlanesInterpolated(sec) && (sec->heightsec == nullptr || !PlanesInterpolated(sec->heightsec))) SectorPrintEpoch[index] = MissingHackEpoch;
	}
	return SectorPrints[index];
}

uint32_t MissingHackSettledEpoch(sector_t* sec)
{
	return SectorPrintEpoch[sec->Index()] == MissingHackEpoch ? MissingHackEpoch : 0;
}

uint32_t MissingHackCurrentEpoch()
{
	return MissingHackEpoch;
}

CCMD(missinghack_stats)
{
	Printf("MISSINGHACK seg_hits=%llu seg_misses=%llu search_hits=%llu search_misses=%llu mismatches=%llu searches_kept=%zu\n",
		(unsigned long long)MissingHackStats[0], (unsigned long long)MissingHackStats[1], (unsigned long long)MissingHackStats[2],
		(unsigned long long)MissingHackStats[3], (unsigned long long)MissingHackStats[4], MissingSearches.size());
	if (argv.argc() > 1) memset(MissingHackStats, 0, sizeof(MissingHackStats));
}

// [Karto] The view's planes. Only the four sides are tested: with depth clamping the near and far ones cut nothing off.
static float FillPlanes[24];

bool HWDrawInfo::CachedMissingSearch(int kind, subsector_t* subsec, float planez)
{
	auto run = [&]()
	{
		switch (kind)
		{
		case 0: return DoOneSectorUpper(subsec, planez, in_area);
		case 1: return DoOneSectorLower(subsec, planez, in_area);
		case 2: return DoFakeCeilingBridge(subsec, planez, in_area);
		default: return DoFakeBridge(subsec, planez, in_area);
		}
	};
	if (!r_missinghackcache) return run();
	uint32_t bits;
	memcpy(&bits, &planez, sizeof(bits));
	auto& slots = MissingSearchSlots[kind][int(in_area) & 3];
	if (slots.empty()) slots.assign(Level->subsectors.Size(), -1);
	int* slot = &slots[subsec->Index()];
	for (int depth = 1; *slot >= 0 && MissingSearches[*slot].Planez != bits && depth < 4; ++depth) slot = &MissingSearches[*slot].Next;
	if (*slot < 0)
	{
		*slot = int(MissingSearches.size());
		MissingSearches.emplace_back();
	}
	auto& e = MissingSearches[*slot];
	if (e.Stored && e.Planez == bits)
	{
		bool valid = true;
		if (e.Epoch != MissingHackEpoch)
		{
			uint32_t epoch = MissingHackEpoch;
			for (auto& dep : e.Sectors)
			{
				if (MissingHackSectorPrint(dep.first) != dep.second) { valid = false; break; }
				if (!MissingHackSettledEpoch(dep.first)) epoch = 0;
			}
			for (size_t i = 0; valid && i < e.Sides.size(); ++i)
			{
				auto& dep = e.Sides[i];
				valid = dep.Side->GetTexture(side_t::top).GetIndex() == dep.Top && dep.Side->GetTexture(side_t::bottom).GetIndex() == dep.Bottom;
			}
			e.Epoch = valid ? epoch : 0;
		}
		if (valid)
		{
			++MissingHackStats[2];
			if (e.Ok || r_missinghackcache_verify)
				for (auto sub : e.Handled) HandledSubsectors.Push(sub);
			if (r_missinghackcache_verify)
			{
				TArray<subsector_t*> replayed = HandledSubsectors;
				HandledSubsectors.Clear();
				rendervalidcount++;
				subsec->validcount = rendervalidcount;
				const bool ok = run();
				bool same = ok == e.Ok && HandledSubsectors.Size() == replayed.Size();
				for (unsigned i = 0; same && i < replayed.Size(); ++i) same = HandledSubsectors[i] == replayed[i];
				if (!same) ++MissingHackStats[4];
				HandledSubsectors = std::move(replayed);
			}
			return e.Ok;
		}
	}
	++MissingHackStats[3];
	FMissingDeps deps;
	if (++MissingDepPass == 0)
	{
		std::fill(SectorDepPass.begin(), SectorDepPass.end(), 0);
		std::fill(SideDepPass.begin(), SideDepPass.end(), 0);
		MissingDepPass = 1;
	}
	const unsigned first = HandledSubsectors.Size();
	MissingDeps = &deps;
	const bool ok = run();
	MissingDeps = nullptr;
	e.Stored = false;
	if (!MissingHackCanStore()) return ok;
	e.Planez = bits;
	e.Epoch = 0;
	e.Ok = ok;
	e.Handled.clear();
	for (unsigned i = first; i < HandledSubsectors.Size(); ++i) e.Handled.push_back(HandledSubsectors[i]);
	e.Sectors.clear();
	for (auto sec : deps.Sectors) e.Sectors.push_back({ sec, ComputeSectorPrint(sec) });
	e.Sides.clear();
	for (auto side : deps.Sides) e.Sides.push_back({ side, side->GetTexture(side_t::top).GetIndex(), side->GetTexture(side_t::bottom).GetIndex() });
	e.Stored = MissingHackCanStore();
	return ok;
}

//==========================================================================
//
// Create render list entries from the data generated below
//
//==========================================================================

void HWDrawInfo::DispatchRenderHacks()
{
	TMap<int, gl_subsectorrendernode*>::Pair *pair;
	TMap<int, gl_floodrendernode*>::Pair *fpair;
	TMap<int, gl_subsectorrendernode*>::Iterator ofi(otherFloorPlanes);
	HWFlat glflat;
	glflat.section = nullptr;
	// [Karto] ProcessSector reads 3D floor light lists, which a worker tic may be rebuilding.
	std::shared_lock<std::shared_mutex> xfloors(XFloorRebuildLock);
	while (ofi.NextPair(pair))
	{
		auto sec = hw_FakeFlat(&Level->sectors[pair->Key], in_area, false);
		glflat.ProcessSector(this, sec, SSRF_RENDERFLOOR | SSRF_PLANEHACK);
	}

	TMap<int, gl_subsectorrendernode*>::Iterator oci(otherCeilingPlanes);
	while (oci.NextPair(pair))
	{
		auto sec = hw_FakeFlat(&Level->sectors[pair->Key], in_area, false);
		glflat.ProcessSector(this, sec, SSRF_RENDERCEILING | SSRF_PLANEHACK);
	}

	TMap<int, gl_floodrendernode*>::Iterator ffi(floodFloorSegs);
	while (ffi.NextPair(fpair))
	{
		auto sec = hw_FakeFlat(&Level->sectors[fpair->Key], in_area, false);
		glflat.ProcessSector(this, sec, SSRF_RENDERFLOOR | SSRF_FLOODHACK);
	}

	TMap<int, gl_floodrendernode*>::Iterator fci(floodCeilingSegs);
	while (fci.NextPair(fpair))
	{
		auto sec = hw_FakeFlat(&Level->sectors[fpair->Key], in_area, false);
		glflat.ProcessSector(this, sec, SSRF_RENDERCEILING | SSRF_FLOODHACK);
	}
}


//==========================================================================
//
// Get the nodes from the render data allocator so we don't have to keep track of them ourselves.
//
//==========================================================================

static gl_subsectorrendernode *NewSubsectorRenderNode()
{
	return (gl_subsectorrendernode*)RenderDataAllocator.Alloc(sizeof(gl_subsectorrendernode));
}

static gl_floodrendernode *NewFloodRenderNode()
{
	return (gl_floodrendernode*)RenderDataAllocator.Alloc(sizeof(gl_floodrendernode));
}

//==========================================================================
//
// light setup for render hacks.
// This can ignore many of the special checks because
// this will never be translucent and never be part of a portal or a 3D floor
//
//==========================================================================

namespace
{
	struct FSectionLights
	{
		uint32_t Pass = 0;
		const secplane_t* Plane = nullptr;
		int Group = 0, Index = -1;
	};
	std::vector<FSectionLights> SectionLights;
	uint32_t SectionLightPass = 0;
}

int HWDrawInfo::SetupLightsForOtherPlane(subsector_t * sub, FDynLightData &lightdata, const secplane_t *plane)
{
	if (Level->HasDynamicLights && !isFullbrightScene())
	{
		if (SectionLights.size() != Level->sections.allSections.Size()) SectionLights.assign(Level->sections.allSections.Size(), {});
		auto& shared = SectionLights[Level->sections.SectionIndex(sub->section)];
		const int group = sub->sector->PortalGroup;
		if (r_sectionlights && shared.Pass == SectionLightPass && shared.Plane == plane && shared.Group == group) return shared.Index;

		Plane p;

		lightdata.Clear();
		for(FDynamicLight * light : sub->section->dlist)
		{
			if (!light->IsActive())
			{
				continue;
			}
			iter_dlightf++;

			p.Set(plane->Normal(), plane->fD());
			draw_dlightf += GetLight(lightdata, sub->sector->PortalGroup, p, light, true);
		}

		shared = { SectionLightPass, plane, group, screen->mLights->UploadLights(lightdata) };
		return shared.Index;
	}
	else return -1;
}

//==========================================================================
//
// Vertex setup for extra planes
//
//==========================================================================

// [Karto] Fill-plane vertices depend only on the subsector's geometry and the plane, so they are cached per (subsector,
// plane) while the plane's exact values hold.
namespace
{
	struct FFillVertex
	{
		float x, z, y, u, v;
	};

	struct FFillVertexCache
	{
		const secplane_t* Plane = nullptr;
		DVector3 Normal;
		double D = 0, NegIC = 0;
		std::vector<FFillVertex> Vertices;
		float Box[6] = {};
		int Resident = -1;
		uint32_t Written = 0;
	};

	struct FFillVertexKey
	{
		const subsector_t* Sub;
		const secplane_t* Plane;
		bool operator==(const FFillVertexKey& other) const { return Sub == other.Sub && Plane == other.Plane; }
	};

	struct FFillVertexKeyHash
	{
		size_t operator()(const FFillVertexKey& key) const
		{
			return std::hash<const void*>()(key.Sub) * size_t(33) ^ std::hash<const void*>()(key.Plane);
		}
	};

	std::unordered_map<FFillVertexKey, FFillVertexCache, FFillVertexKeyHash> FillVertexCache;
	std::vector<FFillVertexCache*> FillVertexLast;
	const FLevelLocals* FillVertexLevel = nullptr;
	int FillVertexStartTime = 0;
	unsigned FillVertexOwner = 0;
}

int HWDrawInfo::CreateOtherPlaneVertices(subsector_t *sub, const secplane_t *plane)
{
	// [Karto] A reload reuses addresses; starttime separates maps that share the Level object.
	if (r_fillvertexcache && (FillVertexLevel != Level || FillVertexStartTime != Level->starttime || FillVertexOwner != screen->mVertexData->Generation))
	{
		FillVertexCache.clear();
		FillVertexLast.assign(Level->subsectors.Size(), nullptr);
		FillVertexLevel = Level;
		FillVertexStartTime = Level->starttime;
		FillVertexOwner = screen->mVertexData->Generation;
		screen->mVertexData->ResidentLow = screen->mVertexData->ResidentStart;
	}
	FFillVertexCache* cached = nullptr;
	if (r_fillvertexcache)
	{
		auto& last = FillVertexLast[sub->Index()];
		if (last == nullptr || last->Plane != plane)
		{
			last = &FillVertexCache[{ sub, plane }];
			last->Plane = plane;
		}
		{
			auto& e = *last;
			if (e.Vertices.size() == sub->numlines && e.D == plane->D && e.NegIC == plane->negiC &&
				e.Normal.X == plane->normal.X && e.Normal.Y == plane->normal.Y && e.Normal.Z == plane->normal.Z)
				cached = &e;
		}
		if (cached == nullptr)
		{
			auto& e = *last;
			e.Normal = plane->normal;
			e.D = plane->D;
			e.NegIC = plane->negiC;
			e.Vertices.resize(sub->numlines);
			for (unsigned int k = 0; k < sub->numlines; k++)
			{
				vertex_t *vt = sub->firstline[k].v1;
				e.Vertices[k] = { float(vt->fX()), float(plane->ZatPoint(vt)), float(vt->fY()), float(vt->fX() / 64.), float(-vt->fY() / 64.) };
			}
			for (int k = 0; k < 3; ++k)
			{
				e.Box[k] = FLT_MAX;
				e.Box[k + 3] = -FLT_MAX;
			}
			for (auto& v : e.Vertices)
			{
				const float at[] = { v.x, v.z, v.y };
				for (int k = 0; k < 3; ++k)
				{
					e.Box[k] = std::min(e.Box[k], at[k] - 1.f);
					e.Box[k + 3] = std::max(e.Box[k + 3], at[k] + 1.f);
				}
			}
			e.Written = 0;
			cached = &e;
		}
	}
	// [Karto] Each copy of the persistent buffer gets the fan once, while the frame reading the other copy is in flight.
	if (cached && r_missinghackcache && screen->BuffersArePersistent())
	{
		if (cached->Resident < 0 && screen->mVertexData->ResidentLow + sub->numlines <= screen->mVertexData->ResidentHigh)
		{
			cached->Resident = int(screen->mVertexData->ResidentLow);
			screen->mVertexData->ResidentLow += sub->numlines;
			cached->Written = 0;
		}
		if (cached->Resident >= 0)
		{
			const uint32_t bit = 1u << screen->mVertexData->GetPipelinePos();
			if (!(cached->Written & bit))
			{
				FFlatVertex* ptr = screen->mVertexData->GetBuffer(cached->Resident);
				for (auto& src : cached->Vertices) (ptr++)->Set(src.x, src.z, src.y, src.u, src.v, 0.f, 0.f, -1.f);
				cached->Written |= bit;
			}
			return cached->Resident;
		}
	}
	auto alloc = screen->mVertexData->AllocVertices(sub->numlines);
	auto ptr = alloc.first;
	if (cached == nullptr)
	{
		for (unsigned int k = 0; k < sub->numlines; k++)
		{
			vertex_t *vt = sub->firstline[k].v1;
			ptr->x = vt->fX();
			ptr->z = plane->ZatPoint(vt);
			ptr->y = vt->fY();
			ptr->u = vt->fX() / 64.f;
			ptr->v = -vt->fY() / 64.f;
			ptr++;
		}
	}
	else
	{
		const FFillVertex* src = cached->Vertices.data();
		for (unsigned int k = 0; k < sub->numlines; k++, ptr++, src++)
		{
			ptr->x = src->x;
			ptr->z = src->z;
			ptr->y = src->y;
			ptr->u = src->u;
			ptr->v = src->v;
		}
	}
	return alloc.second;
}

//==========================================================================
//
// Adds the handled subsectors' planes to a sector's render list
//
//==========================================================================

void HWDrawInfo::AddOtherPlanes(int sector, bool ceiling)
{
	auto& planes = ceiling ? otherCeilingPlanes : otherFloorPlanes;
	const secplane_t* plane = ceiling ? &Level->sectors[sector].ceilingplane : &Level->sectors[sector].floorplane;
	auto pNode = planes.CheckKey(sector);
	gl_subsectorrendernode* first = pNode ? *pNode : nullptr;
	gl_subsectorrendernode* head = first;
	for (auto sub : HandledSubsectors)
	{
		const int vertexindex = CreateOtherPlaneVertices(sub, plane);
		if (r_fillvertexcache && !WorldModeBoxVisible(FillPlanes, FillVertexLast[sub->Index()]->Box, 4)) continue;
		gl_subsectorrendernode* node = NewSubsectorRenderNode();
		node->sub = sub;
		node->next = head;
		node->vertexindex = vertexindex;
		node->lightindex = SetupLightsForOtherPlane(sub, lightdata, plane);
		head = node;
	}
	if (head != first) planes[sector] = head;
}

//==========================================================================
//
// Collects all sectors that might need a fake ceiling
//
//==========================================================================
void HWDrawInfo::AddUpperMissingTexture(side_t * side, subsector_t *sub, float Backheight)
{
	if (!side->segs[0]->backsector) return;

	for (int i = 0; i < side->numsegs; i++)
	{
		seg_t *seg = side->segs[i];

		// we need find the seg belonging to the passed subsector
		if (seg->Subsector == sub)
		{
			MissingTextureInfo mti = {};
			MissingSegInfo msi;


			if (sub->render_sector != sub->sector || seg->frontsector != sub->sector)
			{
				return;
			}

			if (r_missinghackcache && MissingUpperTextures.Size() == 0) BeginMissingEntries(0, &MissingUpperTextures, Level);
			const int found = FindMissingEntry(0, MissingUpperTextures, sub);
			if (found >= 0)
			{
				const unsigned i = unsigned(found);
				// Use the lowest adjoining height to draw a fake ceiling if necessary
				if (Backheight < MissingUpperTextures[i].Planez)
				{
					MissingUpperTextures[i].Planez = Backheight;
					MissingUpperTextures[i].seg = seg;
				}

				msi.MTI_Index = i;
				msi.seg = seg;
				MissingUpperSegs.Push(msi);
				return;
			}
			mti.seg = seg;
			mti.sub = sub;
			mti.Planez = Backheight;
			msi.MTI_Index = MissingUpperTextures.Push(mti);
			NoteMissingEntry(0, &MissingUpperTextures, sub, unsigned(msi.MTI_Index));
			msi.seg = seg;
			MissingUpperSegs.Push(msi);
		}
	}
}

//==========================================================================
//
// Collects all sectors that might need a fake floor
//
//==========================================================================
void HWDrawInfo::AddLowerMissingTexture(side_t * side, subsector_t *sub, float Backheight)
{
	sector_t *backsec = side->segs[0]->backsector;
	if (!backsec) return;
	if (backsec->transdoor)
	{
		// Transparent door hacks alter the backsector's floor height so we should not
		// process the missing texture for them.
		if (backsec->transdoorheight == backsec->GetPlaneTexZ(sector_t::floor)) return;
	}

	// we need to check all segs of this sidedef
	for (int i = 0; i < side->numsegs; i++)
	{
		seg_t *seg = side->segs[i];

		// we need find the seg belonging to the passed subsector
		if (seg->Subsector == sub)
		{
			MissingTextureInfo mti = {};
			MissingSegInfo msi;

			subsector_t * sub = seg->Subsector;

			if (sub->render_sector != sub->sector || seg->frontsector != sub->sector)
			{
				return;
			}

			// Ignore FF_FIX's because they are designed to abuse missing textures
			if (seg->backsector->e->XFloor.ffloors.Size() && (seg->backsector->e->XFloor.ffloors[0]->flags&(FF_FIX | FF_SEETHROUGH)) == FF_FIX)
			{
				return;
			}

			if (r_missinghackcache && MissingLowerTextures.Size() == 0) BeginMissingEntries(1, &MissingLowerTextures, Level);
			const int found = FindMissingEntry(1, MissingLowerTextures, sub);
			if (found >= 0)
			{
				const unsigned i = unsigned(found);
				// Use the highest adjoining height to draw a fake floor if necessary
				if (Backheight > MissingLowerTextures[i].Planez)
				{
					MissingLowerTextures[i].Planez = Backheight;
					MissingLowerTextures[i].seg = seg;
				}

				msi.MTI_Index = i;
				msi.seg = seg;
				MissingLowerSegs.Push(msi);
				return;
			}
			mti.seg = seg;
			mti.sub = sub;
			mti.Planez = Backheight;
			msi.MTI_Index = MissingLowerTextures.Push(mti);
			NoteMissingEntry(1, &MissingLowerTextures, sub, unsigned(msi.MTI_Index));
			msi.seg = seg;
			MissingLowerSegs.Push(msi);
		}
	}
}


//==========================================================================
//
//
//
//==========================================================================
bool HWDrawInfo::DoOneSectorUpper(subsector_t * subsec, float Planez, area_t in_area)
{
	// Is there a one-sided wall in this sector?
	// Do this first to avoid unnecessary recursion
	for (uint32_t i = 0; i < subsec->numlines; i++)
	{
		if (subsec->firstline[i].backsector == NULL) return false;
		if (subsec->firstline[i].PartnerSeg == NULL) return false;
	}

	for (uint32_t i = 0; i < subsec->numlines; i++)
	{
		seg_t * seg = subsec->firstline + i;
		subsector_t * backsub = seg->PartnerSeg->Subsector;

		// already checked?
		if (backsub->validcount == rendervalidcount) continue;
		backsub->validcount = rendervalidcount;

		if (seg->frontsector != seg->backsector && seg->linedef)
		{
			// Note: if this is a real line between sectors
			// we can be sure that render_sector is the real sector!

			sector_t * sec = hw_FakeFlat(seg->backsector, in_area, true);
			NoteDepSector(seg->backsector);

			// Don't bother with slopes
			if (sec->ceilingplane.isSlope())  return false;

			// Is the neighboring ceiling lower than the desired height?
			if (sec->GetPlaneTexZ(sector_t::ceiling) < Planez)
			{
				// todo: check for missing textures.
				return false;
			}

			// This is an exact height match which means we don't have to do any further checks for this sector
			if (sec->GetPlaneTexZ(sector_t::ceiling) == Planez)
			{
				// If there's a texture abort
				NoteDepSide(seg->sidedef);
				auto tex = TexMan.GetGameTexture(seg->sidedef->GetTexture(side_t::top));
				if (!tex || !tex->isValid()) continue;
				else return false;
			}
		}
		if (!DoOneSectorUpper(backsub, Planez, in_area)) return false;
	}
	// all checked ok. This subsector is part of the current fake plane

	HandledSubsectors.Push(subsec);
	return 1;
}

//==========================================================================
//
//
//
//==========================================================================
bool HWDrawInfo::DoOneSectorLower(subsector_t * subsec, float Planez, area_t in_area)
{
	// Is there a one-sided wall in this subsector?
	// Do this first to avoid unnecessary recursion
	for (uint32_t i = 0; i < subsec->numlines; i++)
	{
		if (subsec->firstline[i].backsector == NULL) return false;
		if (subsec->firstline[i].PartnerSeg == NULL) return false;
	}

	for (uint32_t i = 0; i < subsec->numlines; i++)
	{
		seg_t * seg = subsec->firstline + i;
		subsector_t * backsub = seg->PartnerSeg->Subsector;

		// already checked?
		if (backsub->validcount == rendervalidcount) continue;
		backsub->validcount = rendervalidcount;

		if (seg->frontsector != seg->backsector && seg->linedef)
		{
			// Note: if this is a real line between sectors
			// we can be sure that render_sector is the real sector!

			sector_t * sec = hw_FakeFlat(seg->backsector, in_area, true);
			NoteDepSector(seg->backsector);

			// Don't bother with slopes
			if (sec->floorplane.isSlope())  return false;

			// Is the neighboring floor higher than the desired height?
			if (sec->GetPlaneTexZ(sector_t::floor) > Planez)
			{
				// todo: check for missing textures.
				return false;
			}

			// This is an exact height match which means we don't have to do any further checks for this sector
			if (sec->GetPlaneTexZ(sector_t::floor) == Planez)
			{
				// If there's a texture abort
				NoteDepSide(seg->sidedef);
				auto tex = TexMan.GetGameTexture(seg->sidedef->GetTexture(side_t::bottom));
				if (!tex || !tex->isValid()) continue;
				else return false;
			}
		}
		if (!DoOneSectorLower(backsub, Planez, in_area)) return false;
	}
	// all checked ok. This sector is part of the current fake plane

	HandledSubsectors.Push(subsec);
	return 1;
}


//==========================================================================
//
//
//
//==========================================================================
bool HWDrawInfo::DoFakeBridge(subsector_t * subsec, float Planez, area_t in_area)
{
	// Is there a one-sided wall in this sector?
	// Do this first to avoid unnecessary recursion
	for (uint32_t i = 0; i < subsec->numlines; i++)
	{
		if (subsec->firstline[i].backsector == NULL) return false;
		if (subsec->firstline[i].PartnerSeg == NULL) return false;
	}

	for (uint32_t i = 0; i < subsec->numlines; i++)
	{
		seg_t * seg = subsec->firstline + i;
		subsector_t * backsub = seg->PartnerSeg->Subsector;

		// already checked?
		if (backsub->validcount == rendervalidcount) continue;
		backsub->validcount = rendervalidcount;

		if (seg->frontsector != seg->backsector && seg->linedef)
		{
			// Note: if this is a real line between sectors
			// we can be sure that render_sector is the real sector!

			sector_t * sec = hw_FakeFlat(seg->backsector, in_area, true);
			NoteDepSector(seg->backsector);

			// Don't bother with slopes
			if (sec->floorplane.isSlope())  return false;

			// Is the neighboring floor higher than the desired height?
			if (sec->GetPlaneTexZ(sector_t::floor) < Planez)
			{
				// todo: check for missing textures.
				return false;
			}

			// This is an exact height match which means we don't have to do any further checks for this sector
			// No texture checks though!
			if (sec->GetPlaneTexZ(sector_t::floor) == Planez) continue;
		}
		if (!DoFakeBridge(backsub, Planez, in_area)) return false;
	}
	// all checked ok. This sector is part of the current fake plane

	HandledSubsectors.Push(subsec);
	return 1;
}

//==========================================================================
//
//
//
//==========================================================================
bool HWDrawInfo::DoFakeCeilingBridge(subsector_t * subsec, float Planez, area_t in_area)
{
	// Is there a one-sided wall in this sector?
	// Do this first to avoid unnecessary recursion
	for (uint32_t i = 0; i < subsec->numlines; i++)
	{
		if (subsec->firstline[i].backsector == NULL) return false;
		if (subsec->firstline[i].PartnerSeg == NULL) return false;
	}

	for (uint32_t i = 0; i < subsec->numlines; i++)
	{
		seg_t * seg = subsec->firstline + i;
		subsector_t * backsub = seg->PartnerSeg->Subsector;

		// already checked?
		if (backsub->validcount == rendervalidcount) continue;
		backsub->validcount = rendervalidcount;

		if (seg->frontsector != seg->backsector && seg->linedef)
		{
			// Note: if this is a real line between sectors
			// we can be sure that render_sector is the real sector!

			sector_t * sec = hw_FakeFlat(seg->backsector, in_area, true);
			NoteDepSector(seg->backsector);

			// Don't bother with slopes
			if (sec->ceilingplane.isSlope())  return false;

			// Is the neighboring ceiling higher than the desired height?
			if (sec->GetPlaneTexZ(sector_t::ceiling) > Planez)
			{
				// todo: check for missing textures.
				return false;
			}

			// This is an exact height match which means we don't have to do any further checks for this sector
			// No texture checks though!
			if (sec->GetPlaneTexZ(sector_t::ceiling) == Planez) continue;
		}
		if (!DoFakeCeilingBridge(backsub, Planez, in_area)) return false;
	}
	// all checked ok. This sector is part of the current fake plane

	HandledSubsectors.Push(subsec);
	return 1;
}


//==========================================================================
//
// Draws the fake planes
//
//==========================================================================
void HWDrawInfo::HandleMissingTextures(area_t in_area)
{
	WorldModePlanes(VPUniforms, FillPlanes);
	if (r_missinghackcache) MissingHackNewPass(Level);
	++SectionLightPass;
	for (unsigned int i = 0; i < MissingUpperTextures.Size(); i++)
	{
		if (!MissingUpperTextures[i].seg) continue;
		HandledSubsectors.Clear();
		rendervalidcount++;

		if (MissingUpperTextures[i].Planez > Viewpoint.Pos.Z)
		{
			// close the hole only if all neighboring sectors are an exact height match
			// Otherwise just fill in the missing textures.
			MissingUpperTextures[i].sub->validcount = rendervalidcount;
			if (CachedMissingSearch(0, MissingUpperTextures[i].sub, MissingUpperTextures[i].Planez))
			{
				sector_t * sec = MissingUpperTextures[i].seg->backsector;
				AddOtherPlanes(sec->sectornum, true);

				if (HandledSubsectors.Size() != 1)
				{
					// mark all subsectors in the missing list that got processed by this
					for (unsigned int j = 0; j < HandledSubsectors.Size(); j++)
					{
						const int k = FindMissingEntry(0, MissingUpperTextures, HandledSubsectors[j]);
						if (k >= 0) MissingUpperTextures[k].seg = NULL;
					}
				}
				else MissingUpperTextures[i].seg = NULL;
				continue;
			}
		}

		if (!MissingUpperTextures[i].seg->PartnerSeg) continue;
		subsector_t *backsub = MissingUpperTextures[i].seg->PartnerSeg->Subsector;
		if (!backsub) continue;
		rendervalidcount++;
		HandledSubsectors.Clear();

		{
			// It isn't a hole. Now check whether it might be a fake bridge
			sector_t * fakesector = hw_FakeFlat(MissingUpperTextures[i].seg->frontsector, in_area, false);
			float planez = (float)fakesector->GetPlaneTexZ(sector_t::ceiling);

			backsub->validcount = rendervalidcount;
			if (CachedMissingSearch(2, backsub, planez))
			{
				AddOtherPlanes(fakesector->sectornum, true);
			}
			continue;
		}
	}

	for (unsigned int i = 0; i < MissingLowerTextures.Size(); i++)
	{
		if (!MissingLowerTextures[i].seg) continue;
		HandledSubsectors.Clear();
		rendervalidcount++;

		if (MissingLowerTextures[i].Planez < Viewpoint.Pos.Z)
		{
			// close the hole only if all neighboring sectors are an exact height match
			// Otherwise just fill in the missing textures.
			MissingLowerTextures[i].sub->validcount = rendervalidcount;
			if (CachedMissingSearch(1, MissingLowerTextures[i].sub, MissingLowerTextures[i].Planez))
			{
				sector_t * sec = MissingLowerTextures[i].seg->backsector;

				AddOtherPlanes(sec->sectornum, false);

				if (HandledSubsectors.Size() != 1)
				{
					// mark all subsectors in the missing list that got processed by this
					for (unsigned int j = 0; j < HandledSubsectors.Size(); j++)
					{
						const int k = FindMissingEntry(1, MissingLowerTextures, HandledSubsectors[j]);
						if (k >= 0) MissingLowerTextures[k].seg = NULL;
					}
				}
				else MissingLowerTextures[i].seg = NULL;
				continue;
			}
		}

		if (!MissingLowerTextures[i].seg->PartnerSeg) continue;
		subsector_t *backsub = MissingLowerTextures[i].seg->PartnerSeg->Subsector;
		if (!backsub) continue;
		rendervalidcount++;
		HandledSubsectors.Clear();

		{
			// It isn't a hole. Now check whether it might be a fake bridge
			sector_t * fakesector = hw_FakeFlat(MissingLowerTextures[i].seg->frontsector, in_area, false);
			float planez = (float)fakesector->GetPlaneTexZ(sector_t::floor);

			backsub->validcount = rendervalidcount;
			if (CachedMissingSearch(3, backsub, planez))
			{
				AddOtherPlanes(fakesector->sectornum, false);
			}
			continue;
		}
	}
}

//==========================================================================
//
//
//
//==========================================================================

void HWDrawInfo::CreateFloodStencilPoly(wallseg * ws, FFlatVertex *vertices)
{
	vertices[0].Set(ws->x1, ws->z1, ws->y1, 0, 0);
	vertices[1].Set(ws->x1, ws->z2, ws->y1, 0, 0);
	vertices[2].Set(ws->x2, ws->z1, ws->y2, 0, 0);
	vertices[3].Set(ws->x2, ws->z2, ws->y2, 0, 0);
}

//==========================================================================
//
//
//
//==========================================================================

void HWDrawInfo::CreateFloodPoly(wallseg * ws, FFlatVertex *vertices, float planez, sector_t * sec, bool ceiling)
{
	float fviewx = Viewpoint.Pos.X;
	float fviewy = Viewpoint.Pos.Y;
	float fviewz = Viewpoint.Pos.Z;

	float prj_fac1 = (planez - fviewz) / (ws->z1 - fviewz);
	float prj_fac2 = (planez - fviewz) / (ws->z2 - fviewz);

	float px1 = fviewx + prj_fac1 * (ws->x1 - fviewx);
	float py1 = fviewy + prj_fac1 * (ws->y1 - fviewy);

	float px2 = fviewx + prj_fac2 * (ws->x1 - fviewx);
	float py2 = fviewy + prj_fac2 * (ws->y1 - fviewy);

	float px3 = fviewx + prj_fac2 * (ws->x2 - fviewx);
	float py3 = fviewy + prj_fac2 * (ws->y2 - fviewy);

	float px4 = fviewx + prj_fac1 * (ws->x2 - fviewx);
	float py4 = fviewy + prj_fac1 * (ws->y2 - fviewy);

	vertices[0].Set(px1, planez, py1, px1 / 64, -py1 / 64);
	vertices[1].Set(px2, planez, py2, px2 / 64, -py2 / 64);
	vertices[2].Set(px4, planez, py4, px4 / 64, -py4 / 64);
	vertices[3].Set(px3, planez, py3, px3 / 64, -py3 / 64);
}

//==========================================================================
//
//
//
//==========================================================================

void HWDrawInfo::AddFloodGap(wallseg * ws, seg_t * seg, sector_t * sec, bool ceiling)
{
	const float box[] = { std::min(ws->x1, ws->x2) - 1.f, std::min(ws->z1, ws->z2) - 1.f, std::min(ws->y1, ws->y2) - 1.f,
		std::max(ws->x1, ws->x2) + 1.f, std::max(ws->z1, ws->z2) + 1.f, std::max(ws->y1, ws->y2) + 1.f };
	if (!WorldModeBoxVisible(FillPlanes, box, 4)) return;
	// [Karto] The one-pass shader has no warp or material variants and discards nothing, so such textures keep the stencil.
	auto tex = TexMan.GetGameTexture(sec->GetTexture(ceiling ? sector_t::ceiling : sector_t::floor), true);
	const bool onepass = r_floodonepass && screen->IsVulkan() && !Viewpoint.bDoOob && !Viewpoint.bDoOrtho &&
		tex && tex->GetShaderIndex() == 0 && !tex->isMasked();
	const float planez = ceiling ? ws->z2 : ws->z1;

	auto vertices = screen->mVertexData->AllocVertices(onepass ? 4 : 8);
	if (onepass)
	{
		vertices.first[0].Set(ws->x1, ws->z2, ws->y1, planez, 0);
		vertices.first[1].Set(ws->x2, ws->z2, ws->y2, planez, 0);
		vertices.first[2].Set(ws->x2, ws->z1, ws->y2, planez, 0);
		vertices.first[3].Set(ws->x1, ws->z1, ws->y1, planez, 0);
	}
	else
	{
		CreateFloodStencilPoly(ws, vertices.first);
		CreateFloodPoly(ws, vertices.first+4, planez, sec, ceiling);
	}

	auto &segs = ceiling ? floodCeilingSegs : floodFloorSegs;
	gl_floodrendernode *node = NewFloodRenderNode();
	auto pNode = segs.CheckKey(sec->sectornum);

	node->next = pNode? *pNode : nullptr;
	node->seg = seg;
	node->vertexindex = vertices.second;
	node->onepass = onepass;
	segs[sec->sectornum] = node;
}

//==========================================================================
//
//
//
//==========================================================================

void HWDrawInfo::PrepareUpperGap(seg_t * seg)
{
	wallseg ws;
	sector_t * fakefsector = hw_FakeFlat(seg->frontsector, in_area, false);
	sector_t * fakebsector = hw_FakeFlat(seg->backsector, in_area, true);

	vertex_t * v1, *v2;

	// Although the plane can be sloped this code will only be called
	// when the edge itself is not.
	double backz = fakebsector->ceilingplane.ZatPoint(seg->v1);
	double frontz = fakefsector->ceilingplane.ZatPoint(seg->v1);

	if (fakebsector->GetTexture(sector_t::ceiling) == skyflatnum) return;
	if (backz < Viewpoint.Pos.Z) return;

	if (seg->sidedef == seg->linedef->sidedef[0])
	{
		v1 = seg->linedef->v1;
		v2 = seg->linedef->v2;
	}
	else
	{
		v1 = seg->linedef->v2;
		v2 = seg->linedef->v1;
	}

	ws.x1 = v1->fX();
	ws.y1 = v1->fY();
	ws.x2 = v2->fX();
	ws.y2 = v2->fY();

	ws.z1 = frontz;
	ws.z2 = backz;

	AddFloodGap(&ws, seg, fakebsector, true);
}


//==========================================================================
//
//
//
//==========================================================================

void HWDrawInfo::PrepareLowerGap(seg_t * seg)
{
	wallseg ws;
	sector_t * fakefsector = hw_FakeFlat(seg->frontsector, in_area, false);
	sector_t * fakebsector = hw_FakeFlat(seg->backsector, in_area, true);

	vertex_t * v1, *v2;

	// Although the plane can be sloped this code will only be called
	// when the edge itself is not.
	double backz = fakebsector->floorplane.ZatPoint(seg->v1);
	double frontz = fakefsector->floorplane.ZatPoint(seg->v1);


	if (fakebsector->GetTexture(sector_t::floor) == skyflatnum) return;
	if (fakebsector->GetPlaneTexZ(sector_t::floor) > Viewpoint.Pos.Z) return;

	if (seg->sidedef == seg->linedef->sidedef[0])
	{
		v1 = seg->linedef->v1;
		v2 = seg->linedef->v2;
	}
	else
	{
		v1 = seg->linedef->v2;
		v2 = seg->linedef->v1;
	}

	ws.x1 = v1->fX();
	ws.y1 = v1->fY();
	ws.x2 = v2->fX();
	ws.y2 = v2->fY();

	ws.z2 = frontz;
	ws.z1 = backz;

	AddFloodGap(&ws, seg, fakebsector, false);
}

//==========================================================================
//
//
//
//==========================================================================

void HWDrawInfo::PrepareUnhandledMissingTextures()
{
	if (!Level->notexturefill)
	{
		// [Karto] Not line_t::validcount: the tic worker's block iterators mark visited lines there during the frame.
		static TArray<int> drawn;
		if (drawn.Size() < Level->lines.Size()) drawn.Resize(Level->lines.Size());
		memset(drawn.Data(), 0, drawn.Size() * sizeof(int));
		for (int i = MissingUpperSegs.Size() - 1; i >= 0; i--)
		{
			int index = MissingUpperSegs[i].MTI_Index;
			if (index >= 0 && MissingUpperTextures[index].seg == NULL) continue;

			seg_t * seg = MissingUpperSegs[i].seg;

			// already done!
			if (drawn[seg->linedef->Index()] & 1) continue;		// already done
			drawn[seg->linedef->Index()] |= 1;
			if (seg->frontsector->GetPlaneTexZ(sector_t::ceiling) < Viewpoint.Pos.Z) continue;	// out of sight

			// FIXME: The check for degenerate subsectors should be more precise
			if (seg->PartnerSeg && (seg->PartnerSeg->Subsector->flags & SSECF_DEGENERATE)) continue;
			if (seg->backsector->transdoor) continue;
			if (seg->backsector->GetTexture(sector_t::ceiling) == skyflatnum) continue;
			if (seg->backsector->ValidatePortal(sector_t::ceiling) != NULL) continue;

			PrepareUpperGap(seg);
		}

		for (int i = MissingLowerSegs.Size() - 1; i >= 0; i--)
		{
			int index = MissingLowerSegs[i].MTI_Index;
			if (index >= 0 && MissingLowerTextures[index].seg == NULL) continue;

			seg_t * seg = MissingLowerSegs[i].seg;

			if (drawn[seg->linedef->Index()] & 2) continue;		// already done
			drawn[seg->linedef->Index()] |= 2;
			if (seg->frontsector->GetPlaneTexZ(sector_t::floor) > Viewpoint.Pos.Z) continue;	// out of sight
			if (seg->backsector->transdoor) continue;
			if (seg->backsector->GetTexture(sector_t::floor) == skyflatnum) continue;
			if (seg->backsector->ValidatePortal(sector_t::floor) != NULL) continue;

			PrepareLowerGap(seg);
		}
	}
	MissingUpperTextures.Clear();
	MissingLowerTextures.Clear();
	MissingUpperSegs.Clear();
	MissingLowerSegs.Clear();

}

//==========================================================================
//
// Multi-sector deep water hacks
//
//==========================================================================

void HWDrawInfo::AddHackedSubsector(subsector_t * sub)
{
	if (!(Level->maptype == MAPTYPE_HEXEN))
	{
		SubsectorHackInfo sh={sub, 0};
		SubsectorHacks.Push (sh);
	}
}

//==========================================================================
//
// Finds a subsector whose plane can be used for rendering
//
//==========================================================================

bool HWDrawInfo::CheckAnchorFloor(subsector_t * sub)
{
	// This subsector has a one sided wall and can be used.
	if (sub->hacked==3) return true;
	if (sub->flags & SSECF_DEGENERATE) return false;

	for(uint32_t j=0;j<sub->numlines;j++)
	{
		seg_t * seg = sub->firstline + j;
		if (!seg->PartnerSeg) return true;

		subsector_t * backsub = seg->PartnerSeg->Subsector;

		// Find a linedef with a different visplane on the other side.
		if (!(backsub->flags & SSECF_DEGENERATE) && seg->linedef &&
			(sub->render_sector != backsub->render_sector && sub->sector != backsub->sector))
		{
			// I'm ignoring slopes, scaling and rotation here. The likelihood of ZDoom maps
			// using such crap hacks is simply too small
			if (sub->render_sector->GetTexture(sector_t::floor) == backsub->render_sector->GetTexture(sector_t::floor) &&
				sub->render_sector->GetPlaneTexZ(sector_t::floor) == backsub->render_sector->GetPlaneTexZ(sector_t::floor) &&
				sub->render_sector->GetFloorLight() == backsub->render_sector->GetFloorLight())
			{
				continue;
			}
			// This means we found an adjoining subsector that clearly would go into another
			// visplane. That means that this subsector can be used as an anchor.
			return true;
		}
	}
	return false;
}

//==========================================================================
//
// Collect connected subsectors that have to be rendered with the same plane
//
//==========================================================================

bool HWDrawInfo::CollectSubsectorsFloor(subsector_t * sub, sector_t * anchor)
{

	// mark it checked
	sub->validcount=rendervalidcount;


	// We must collect any subsector that either is connected to this one with a miniseg
	// or has the same visplane.
	// We must not collect any subsector that  has the anchor's visplane!
	if (!(sub->flags & SSECF_DEGENERATE))
	{
		// Is not being rendered so don't bother.
		if (!(ss_renderflags[sub->Index()] & SSRF_PROCESSED)) return true;

		if (sub->render_sector->GetTexture(sector_t::floor) != anchor->GetTexture(sector_t::floor) ||
			sub->render_sector->GetPlaneTexZ(sector_t::floor) != anchor->GetPlaneTexZ(sector_t::floor) ||
			sub->render_sector->GetFloorLight() != anchor->GetFloorLight())
		{
			if (sub == viewsubsector && Viewpoint.Pos.Z < anchor->GetPlaneTexZ(sector_t::floor)) inview = true;
			HandledSubsectors.Push(sub);
		}
	}

	// We can assume that all segs in this subsector are connected to a subsector that has
	// to be checked as well
	for(uint32_t j=0;j<sub->numlines;j++)
	{
		seg_t * seg = sub->firstline + j;
		if (seg->PartnerSeg)
		{
			subsector_t * backsub = seg->PartnerSeg->Subsector;

			// could be an anchor itself.
			if (!CheckAnchorFloor (backsub)) // must not be an anchor itself!
			{
				if (backsub->validcount!=rendervalidcount)
				{
					if (!CollectSubsectorsFloor (backsub, anchor)) return false;
				}
			}
			else if (sub->render_sector == backsub->render_sector)
			{
				// Any anchor not within the original anchor's visplane terminates the processing.
				if (sub->render_sector->GetTexture(sector_t::floor) != anchor->GetTexture(sector_t::floor) ||
					sub->render_sector->GetPlaneTexZ(sector_t::floor) != anchor->GetPlaneTexZ(sector_t::floor) ||
					sub->render_sector->GetFloorLight() != anchor->GetFloorLight())
				{
					return false;
				}
			}
			if (!seg->linedef || (seg->frontsector==seg->backsector && sub->render_sector!=backsub->render_sector))
				lowersegs.Push(seg);
		}
	}
	return true;
}

//==========================================================================
//
// Finds a subsector whose plane can be used for rendering
//
//==========================================================================

bool HWDrawInfo::CheckAnchorCeiling(subsector_t * sub)
{
	// This subsector has a one sided wall and can be used.
	if (sub->hacked==3) return true;
	if (sub->flags & SSECF_DEGENERATE) return false;

	for(uint32_t j=0;j<sub->numlines;j++)
	{
		seg_t * seg = sub->firstline + j;
		if (!seg->PartnerSeg) return true;

		subsector_t * backsub = seg->PartnerSeg->Subsector;

		// Find a linedef with a different visplane on the other side.
		if (!(backsub->flags & SSECF_DEGENERATE) && seg->linedef &&
			(sub->render_sector != backsub->render_sector && sub->sector != backsub->sector))
		{
			// I'm ignoring slopes, scaling and rotation here. The likelihood of ZDoom maps
			// using such crap hacks is simply too small
			if (sub->render_sector->GetTexture(sector_t::ceiling) == backsub->render_sector->GetTexture(sector_t::ceiling) &&
				sub->render_sector->GetPlaneTexZ(sector_t::ceiling) == backsub->render_sector->GetPlaneTexZ(sector_t::ceiling) &&
				sub->render_sector->GetCeilingLight() == backsub->render_sector->GetCeilingLight())
			{
				continue;
			}
			// This means we found an adjoining subsector that clearly would go into another
			// visplane. That means that this subsector can be used as an anchor.
			return true;
		}
	}
	return false;
}

//==========================================================================
//
// Collect connected subsectors that have to be rendered with the same plane
//
//==========================================================================

bool HWDrawInfo::CollectSubsectorsCeiling(subsector_t * sub, sector_t * anchor)
{
	// mark it checked
	sub->validcount=rendervalidcount;


	// We must collect any subsector that either is connected to this one with a miniseg
	// or has the same visplane.
	// We must not collect any subsector that  has the anchor's visplane!
	if (!(sub->flags & SSECF_DEGENERATE))
	{
		// Is not being rendererd so don't bother.
		if (!(ss_renderflags[sub->Index()]&SSRF_PROCESSED)) return true;

		if (sub->render_sector->GetTexture(sector_t::ceiling) != anchor->GetTexture(sector_t::ceiling) ||
			sub->render_sector->GetPlaneTexZ(sector_t::ceiling) != anchor->GetPlaneTexZ(sector_t::ceiling) ||
			sub->render_sector->GetCeilingLight() != anchor->GetCeilingLight())
		{
			HandledSubsectors.Push(sub);
		}
	}

	// We can assume that all segs in this subsector are connected to a subsector that has
	// to be checked as well
	for(uint32_t j=0;j<sub->numlines;j++)
	{
		seg_t * seg = sub->firstline + j;
		if (seg->PartnerSeg)
		{
			subsector_t * backsub = seg->PartnerSeg->Subsector;

			// could be an anchor itself.
			if (!CheckAnchorCeiling (backsub)) // must not be an anchor itself!
			{
				if (backsub->validcount!=rendervalidcount)
				{
					if (!CollectSubsectorsCeiling (backsub, anchor)) return false;
				}
			}
			else if (sub->render_sector == backsub->render_sector)
			{
				// Any anchor not within the original anchor's visplane terminates the processing.
				if (sub->render_sector->GetTexture(sector_t::ceiling) != anchor->GetTexture(sector_t::ceiling) ||
					sub->render_sector->GetPlaneTexZ(sector_t::ceiling) != anchor->GetPlaneTexZ(sector_t::ceiling) ||
					sub->render_sector->GetCeilingLight() != anchor->GetCeilingLight())
				{
					return false;
				}
			}
		}
	}
	return true;
}

//==========================================================================
//
// Process the subsectors that have been marked as hacked
//
//==========================================================================

void HWDrawInfo::ProcessLowerMinisegs(TArray<seg_t *> &lowersegs)
{
	for(unsigned int j=0;j<lowersegs.Size();j++)
	{
		seg_t * seg=lowersegs[j];
		HWWall wall;
		HWWallDispatcher disp(this);
		wall.ProcessLowerMiniseg(&disp, seg, seg->Subsector->render_sector, seg->PartnerSeg->Subsector->render_sector);
		rendered_lines++;
	}
}


void HWDrawInfo::HandleHackedSubsectors()
{
	viewsubsector = Level->PointInRenderSubsector(Viewpoint.Pos);

	// Each subsector may only be processed once in this loop!
	rendervalidcount++;
	for(unsigned int i=0;i<SubsectorHacks.Size();i++)
	{
		subsector_t * sub = SubsectorHacks[i].sub;
		if (sub->validcount!=rendervalidcount && CheckAnchorFloor(sub))
		{
			// Now collect everything that is connected with this subsector.
			HandledSubsectors.Clear();
			inview=false;
			lowersegs.Clear();
			if (CollectSubsectorsFloor(sub, sub->render_sector))
			{
				AddOtherPlanes(sub->render_sector->sectornum, false);
				if (inview) ProcessLowerMinisegs(lowersegs);
			}
		}
	}

	// Each subsector may only be processed once in this loop!
	rendervalidcount++;
	for(unsigned int i=0;i<SubsectorHacks.Size();i++)
	{
		subsector_t * sub = SubsectorHacks[i].sub;
		if (sub->validcount!=rendervalidcount && CheckAnchorCeiling(sub))
		{
			// Now collect everything that is connected with this subsector.
			HandledSubsectors.Clear();
			if (CollectSubsectorsCeiling(sub, sub->render_sector))
			{
				AddOtherPlanes(sub->render_sector->sectornum, true);
			}
		}
	}


	SubsectorHacks.Clear();
}
