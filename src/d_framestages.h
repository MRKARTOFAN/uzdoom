/*
** d_framestages.h
**
** [Karto] Test-only per-stage frame timers, reported separately for frames that start a tic, collect one, or neither.
*/

#pragma once

#include <cstdint>

enum EFrameStage
{
	FS_Tic,				// G_Ticker
	FS_Publish,			// [Karto] end-of-tics publish and HUD record
	FS_Display,			// D_Display
	FS_UpdateWorldMode,
	FS_Walker,			// [Karto] WorldModeWalkerFrame
	FS_Sprites,			// [Karto] CollectWorldModeSprites (includes HWSprite::Process)
	FS_Sky,				// [Karto] ReplayWorldModeSky
	FS_CreateScene,		// [Karto] whole scene build, contains the four above
	FS_RenderScene,		// [Karto] opaque pass
	FS_SolidSprites,
	FS_SortedList,		// [Karto] sorted translucent list
	FS_AddPass,			// [Karto] r_sprite_addpass list
	FS_Translucent,		// [Karto] whole translucent pass, contains the three above
	FS_Update,			// [Karto] End2DAndUpdate, inside D_Display: submit, present, waiting on the GPU
	FS_GC,				// [Karto] GC::CheckGC
	FS_Net,				// [Karto] NetUpdate, MakeConsistencies
	FS_Predict,			// [Karto] P_UnPredictClient, P_PredictClient
	FS_ClientLogic,		// [Karto] P_RunClientSideLogic
	FS_Sounds,			// [Karto] S_UpdateSounds, VerifyPredictedEntities
	FS_CSThinkers,		// [Karto] client-side thinkers incl. their interpolation reset (inside clientlogic)
	FS_RecreateLights,	// [Karto] per-tic pass over every actor for lights and effects (inside cs thinkers)
	FS_StatusBar,		// [Karto] StatusBar->CallTick (inside clientlogic)
	FS_SolidSort,
	FS_AlphaPass,
	FS_ParticlePass,
	FS_ParticleCollect,	// [Karto] RenderParticles, per subsector
	FS_ParticleKeys,	// [Karto] key build and grouping
	FS_ParticleBuild,	// [Karto] vertex stream build
	FS_ParticleUpload,	// [Karto] vertex stream SetData
	FS_ParticleDraw,	// [Karto] the runs' DrawSprite and draws
	FS_HudRecord,		// [Karto] D_RecordHud (inside publish)
	FS_Count
};

extern bool FrameStagesArmed;

void FrameStageBegin(EFrameStage stage);
void FrameStageEnd(EFrameStage stage);
void FrameStagesFrameStart();
void FrameStagesFrameEnd();

struct FFrameStageScope
{
	EFrameStage Stage;
	bool Active;
	explicit FFrameStageScope(EFrameStage stage) : Stage(stage), Active(FrameStagesArmed)
	{
		if (Active) FrameStageBegin(stage);
	}
	~FFrameStageScope()
	{
		if (Active) FrameStageEnd(Stage);
	}
};
