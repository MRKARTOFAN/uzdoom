#pragma once

#include "zvulkan/vulkanobjects.h"

struct FBakedAOTrace;
class VulkanRenderDevice;

class VkBakedAO
{
public:
	VkBakedAO(VulkanRenderDevice* fb);

	bool CreateTarget(int size, int layers);
	bool Trace(const FBakedAOTrace& trace);

private:
	struct FUpload
	{
		std::unique_ptr<VulkanBuffer> Buffer;
		std::unique_ptr<VulkanDescriptorPool> Pool;
		std::unique_ptr<VulkanDescriptorSet> Set;
		uint8_t* Mapped = nullptr;
		size_t Used = 0;
		uint64_t Frame = 0;
	};

	void CreatePipeline();
	void UploadTree(const FBakedAOTrace& trace);
	FUpload& PrepareUpload(size_t bytes);
	void RetireSet(FUpload& upload);

	VulkanRenderDevice* fb = nullptr;
	int Layers = 0;
	std::unique_ptr<VulkanShader> Shader;
	std::unique_ptr<VulkanDescriptorSetLayout> SetLayout;
	std::unique_ptr<VulkanPipelineLayout> PipelineLayout;
	std::unique_ptr<VulkanPipeline> Pipeline;
	std::unique_ptr<VulkanBuffer> Nodes, Triangles;
	FUpload Uploads[2];
};
