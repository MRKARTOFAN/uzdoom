/*
** vk_framebuffer.cpp
**
** Vulkan backend
**
**---------------------------------------------------------------------------
**
** Copyright 2017-2025 GZDoom Maintainers and Contributors
** Copyright 2025-2026 UZDoom Maintainers and Contributors
**
** SPDX-License-Identifier: GPL-3.0-or-later
**
**---------------------------------------------------------------------------
**
** Copyright 2016-2020 Magnus Norddahl
**
** SPDX-License-Identifier: Zlib
**
**---------------------------------------------------------------------------
**
*/

#include <zvulkan/vulkanobjects.h>
#include <zvulkan/vulkandevice.h>
#include <zvulkan/vulkanbuilders.h>
#include <zvulkan/vulkanswapchain.h>
#include "vulkan/system/vk_renderdevice.h"
#include "vulkan/system/vk_commandbuffer.h"
#include "vulkan/renderer/vk_postprocess.h"
#include "vk_framebuffer.h"

CVAR(Bool, vk_hdr, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG);
CVAR(Bool, vk_exclusivefullscreen, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG);

CVAR(Bool, vk_present_thread, true, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

VkFramebufferManager::VkFramebufferManager(VulkanRenderDevice* fb) : fb(fb)
{
	SwapChain = VulkanSwapChainBuilder()
		.Create(fb->device.get());

	for (auto& semaphore : SwapChainImageAvailableSemaphore)
	{
		semaphore = SemaphoreBuilder()
			.DebugName("SwapChainImageAvailableSemaphore")
			.Create(fb->device.get());
	}
}

VkFramebufferManager::~VkFramebufferManager()
{
	if (!PresentThread.joinable()) return;
	{
		std::lock_guard<std::mutex> lock(PresentMutex);
		PresentStop = true;
	}
	PresentWake.notify_one();
	PresentThread.join();
}

void VkFramebufferManager::AcquireImage()
{
	FinishPresent();
	bool exclusiveFullscreen = fb->IsFullscreen() && vk_exclusivefullscreen;
	if (SwapChain->Lost() || fb->GetClientWidth() != CurrentWidth || fb->GetClientHeight() != CurrentHeight || fb->GetVSync() != CurrentVSync || CurrentHdr != vk_hdr || CurrentExclusiveFullscreen != exclusiveFullscreen)
	{
		// [Karto] The parked frame may still render into these framebuffers, and a finished frame's present still holds its semaphore.
		fb->GetCommands()->WaitForPendingFrame();
		vkDeviceWaitIdle(fb->device->device);
		Framebuffers.clear();

		CurrentWidth = fb->GetClientWidth();
		CurrentHeight = fb->GetClientHeight();
		CurrentVSync = fb->GetVSync();
		CurrentHdr = vk_hdr;
		CurrentExclusiveFullscreen = exclusiveFullscreen;

		SwapChain->Create(CurrentWidth, CurrentHeight, CurrentVSync ? 2 : 3, CurrentVSync, CurrentHdr, CurrentExclusiveFullscreen);

		RenderFinishedSemaphores.clear();
		for (int i = 0; i < SwapChain->ImageCount(); i++)
		{
			RenderFinishedSemaphores.push_back(SemaphoreBuilder()
				.DebugName("RenderFinishedSemaphore")
				.Create(fb->device.get()));
		}
	}

	AcquireSlot = fb->GetCommands()->GetFrameSlot();
	PresentImageIndex = SwapChain->AcquireImage(GetImageAvailableSemaphore());
	if (PresentImageIndex != -1)
	{
		fb->GetPostprocess()->DrawPresentTexture(fb->mOutputLetterbox, true, false);
	}
}

void VkFramebufferManager::QueuePresent()
{
	if (PresentImageIndex == -1) return;
	// [Karto] Presenting costs the caller 0.2 ms even with an idle GPU.
	if (!vk_present_thread || CurrentExclusiveFullscreen || std::thread::hardware_concurrency() <= 2)
	{
		SwapChain->QueuePresent(PresentImageIndex, RenderFinishedSemaphores[PresentImageIndex].get());
		return;
	}
	if (!PresentThread.joinable()) PresentThread = std::thread([this] { PresentLoop(); });
	{
		std::lock_guard<std::mutex> lock(PresentMutex);
		PresentJob = PresentImageIndex;
	}
	PresentPending = true;
	PresentWake.notify_one();
}

// [Karto] The queue and the swapchain allow one caller at a time: every submit, acquire and idle wait calls this first.
void VkFramebufferManager::FinishPresent()
{
	if (!PresentPending) return;
	PresentPending = false;
	std::unique_lock<std::mutex> lock(PresentMutex);
	PresentDone.wait(lock, [this] { return PresentJob == -1; });
	if (PresentError) std::rethrow_exception(std::exchange(PresentError, nullptr));
}

void VkFramebufferManager::PresentLoop()
{
	std::unique_lock<std::mutex> lock(PresentMutex);
	while (true)
	{
		PresentWake.wait(lock, [this] { return PresentStop || PresentJob != -1; });
		if (PresentJob == -1) return;
		const int index = PresentJob;
		lock.unlock();
		std::exception_ptr error;
		try
		{
			SwapChain->QueuePresent(index, RenderFinishedSemaphores[index].get());
		}
		catch (...)
		{
			error = std::current_exception();
		}
		lock.lock();
		PresentError = error;
		PresentJob = -1;
		PresentDone.notify_one();
	}
}
