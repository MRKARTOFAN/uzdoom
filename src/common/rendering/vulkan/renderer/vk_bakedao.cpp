#include "vk_bakedao.h"
#include "hw_bakedaotrace.h"
#include "printf.h"
#include "vulkan/system/vk_commandbuffer.h"
#include "vulkan/system/vk_renderdevice.h"
#include "vulkan/textures/vk_texture.h"
#include "zvulkan/vulkanbuilders.h"
#include <algorithm>
#include <cstring>

static const char* BakedAOSource = R"(#version 450
layout(local_size_x = 64) in;
layout(push_constant) uniform PC { uint Count, Base, PoolRoot, Pad; float Radius, Strength, Exponent, Bias; } pc;
struct Node { vec3 Lo; uint First; vec3 Hi; uint Count; };
struct Triangle { vec3 V0; uint Surface; vec3 E1; uint Occludes; vec3 E2; uint Ordinal; };
layout(std430, set = 0, binding = 0) readonly buffer Nodes { Node N[]; };
layout(std430, set = 0, binding = 1) readonly buffer Triangles { Triangle T[]; };
layout(std430, set = 0, binding = 2) readonly buffer Texels { uint X[]; };
layout(set = 0, binding = 3, r8) uniform writeonly image2DArray Target;
const int StackSize = 48;
uint Stack[StackSize];
float Enters[StackSize];

vec3 Normal(uint packed)
{
	vec2 e = unpackSnorm2x16(packed);
	vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	return normalize(n);
}

float Enter(vec3 lo, vec3 hi, vec3 o, vec3 inv, float best)
{
	vec3 a = (lo - o) * inv, b = (hi - o) * inv;
	vec3 n = min(a, b), f = max(a, b);
	float t0 = max(max(n.x, n.y), max(n.z, 0.0)), t1 = min(min(f.x, f.y), min(f.z, best));
	return t0 <= t1 ? t0 : 1e30;
}

bool AnyInFront(vec3 o, vec3 n)
{
	int depth = 2;
	Stack[0] = 0u;
	Stack[1] = pc.PoolRoot;
	while (depth > 0)
	{
		Node node = N[Stack[--depth]];
		vec3 gap = clamp(o, node.Lo, node.Hi) - o;
		if (dot(gap, gap) >= pc.Radius * pc.Radius) continue;
		vec3 front = mix(node.Lo, node.Hi, greaterThan(n, vec3(0.0)));
		if (dot(front - o, n) <= 0.0) continue;
		if (node.Count == 0u)
		{
			if (depth > StackSize - 2) return true;
			Stack[depth++] = node.First;
			Stack[depth++] = node.First + 1u;
			continue;
		}
		for (uint i = node.First; i < node.First + node.Count; ++i)
		{
			Triangle t = T[i];
			if (t.Occludes != 0u && max(dot(t.V0 - o, n), max(dot(t.V0 + t.E1 - o, n), dot(t.V0 + t.E2 - o, n))) > 0.0) return true;
		}
	}
	return false;
}

float Occlusion(vec3 o, vec3 d)
{
	vec3 inv = 1.0 / mix(d, vec3(1e-9), lessThan(abs(d), vec3(1e-9)));
	float best = pc.Radius;
	int depth = 2;
	Stack[0] = pc.PoolRoot;
	Enters[0] = Enter(N[pc.PoolRoot].Lo, N[pc.PoolRoot].Hi, o, inv, best);
	Stack[1] = 0u;
	Enters[1] = Enter(N[0].Lo, N[0].Hi, o, inv, best);
	while (depth > 0)
	{
		--depth;
		if (Enters[depth] >= best) continue;
		uint first = N[Stack[depth]].First, count = N[Stack[depth]].Count;
		if (count == 0u)
		{
			float a = Enter(N[first].Lo, N[first].Hi, o, inv, best), b = Enter(N[first + 1u].Lo, N[first + 1u].Hi, o, inv, best);
			uint nearer = a <= b ? 0u : 1u;
			if (max(a, b) < best && depth < StackSize) { Stack[depth] = first + 1u - nearer; Enters[depth++] = max(a, b); }
			if (min(a, b) < best && depth < StackSize) { Stack[depth] = first + nearer; Enters[depth++] = min(a, b); }
			continue;
		}
		for (uint i = first; i < first + count; ++i)
		{
			Triangle t = T[i];
			if (t.Occludes == 0u) continue;
			vec3 p = cross(d, t.E2);
			float det = dot(t.E1, p);
			if (abs(det) < 1e-6) continue;
			vec3 s = o - t.V0;
			float u = dot(s, p) / det;
			if (u < 0.0 || u > 1.0) continue;
			vec3 q = cross(s, t.E1);
			float v = dot(d, q) / det;
			if (v < 0.0 || u + v > 1.0) continue;
			float hit = dot(t.E2, q) / det;
			if (hit > 0.0 && hit < best) best = hit;
		}
	}
	return 1.0 - best * best / (pc.Radius * pc.Radius);
}

void main()
{
	if (gl_GlobalInvocationID.x >= pc.Count) return;
	uint at = pc.Base + gl_GlobalInvocationID.x * 5u;
	vec3 o = uintBitsToFloat(uvec3(X[at], X[at + 1u], X[at + 2u]));
	vec3 n = Normal(X[at + 3u]);
	uint target = X[at + 4u];
	float open = 1.0;
	if (AnyInFront(o, n))
	{
		vec3 t = normalize(abs(n.y) > 0.9 ? cross(n, vec3(1, 0, 0)) : cross(n, vec3(0, 1, 0))), b = cross(n, t);
		float occlusion = 0.0;
		for (uint i = 0u; i < 64u; ++i)
		{
			float u = (float(i) + 0.5) / 64.0, z = sqrt(1.0 - u);
			if (z <= pc.Bias) break;
			float angle = 6.2831853 * (float(bitfieldReverse(i)) / 4294967296.0 + 0.013), r = sqrt(u);
			occlusion += (z - pc.Bias) / ((1.0 - pc.Bias) * z) * Occlusion(o, t * (r * cos(angle)) + b * (r * sin(angle)) + n * z);
		}
		open = max(1.0 - pc.Strength * occlusion / 64.0, 0.0);
	}
	imageStore(Target, ivec3(target & 4095u, (target >> 12) & 4095u, target >> 24), vec4(pow(open, pc.Exponent)));
}
)";

struct FBakedAOPush
{
	uint32_t Count, Base, PoolRoot, Pad;
	float Radius, Strength, Exponent, Bias;
};

VkBakedAO::VkBakedAO(VulkanRenderDevice* fb) : fb(fb)
{
}

bool VkBakedAO::CreateTarget(int size, int layers)
{
	if (!fb->device->EnabledFeatures.Features.shaderStorageImageExtendedFormats) return false;
	try
	{
		fb->GetTextureManager()->CreateBakedAO(size, layers);
		Layers = layers;
		for (auto& upload : Uploads) RetireSet(upload);
		return true;
	}
	catch (const CVulkanError& error)
	{
		Printf("Baked AO unavailable: %s\n", error.what());
		return false;
	}
}

void VkBakedAO::CreatePipeline()
{
	auto device = fb->device.get();
	Shader = ShaderBuilder().Type(ShaderType::Compute).AddSource("baked_ao", BakedAOSource).DebugName("BakedAO").Create("baked_ao", device);
	DescriptorSetLayoutBuilder layout;
	for (int i = 0; i < 3; ++i) layout.AddBinding(i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT);
	SetLayout = layout.AddBinding(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT).DebugName("BakedAOSetLayout").Create(device);
	PipelineLayout = PipelineLayoutBuilder().AddSetLayout(SetLayout.get()).AddPushConstantRange(VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FBakedAOPush))
		.DebugName("BakedAOPipelineLayout").Create(device);
	Pipeline = ComputePipelineBuilder().Layout(PipelineLayout.get()).ComputeShader(Shader.get()).DebugName("BakedAOPipeline").Create(device);
}

void VkBakedAO::RetireSet(FUpload& upload)
{
	auto deletes = fb->GetCommands()->DrawDeleteList.get();
	if (upload.Set) deletes->Add(std::move(upload.Set));
	if (upload.Pool) deletes->Add(std::move(upload.Pool));
}

void VkBakedAO::UploadTree(const FBakedAOTrace& trace)
{
	auto commands = fb->GetCommands();
	auto cmd = commands->GetTransferCommands();
	auto upload = [&](std::unique_ptr<VulkanBuffer>& buffer, const void* data, size_t bytes, size_t capacity, const char* name)
	{
		if (buffer) commands->DrawDeleteList->Add(std::move(buffer));
		buffer = BufferBuilder().Usage(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_GPU_ONLY)
			.Size(capacity).DebugName(name).Create(fb->device.get());
		if (!bytes) return;
		auto staging = BufferBuilder().Usage(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_CPU_ONLY).Size(bytes).DebugName("BakedAOStaging")
			.Create(fb->device.get());
		memcpy(staging->Map(0, bytes), data, bytes);
		staging->Unmap();
		cmd->copyBuffer(staging.get(), buffer.get(), 0, 0, bytes);
		commands->TransferDeleteList->Add(std::move(staging));
	};
	upload(Nodes, trace.Nodes, size_t(trace.NodeCount) * 32, size_t(trace.NodeCount + trace.PoolNodes) * 32, "BakedAONodes");
	upload(Triangles, trace.Triangles, size_t(trace.TriangleCount) * 48, size_t(trace.TriangleCount + trace.PoolTriangles) * 48, "BakedAOTriangles");
	for (auto& upload : Uploads) RetireSet(upload);
}

VkBakedAO::FUpload& VkBakedAO::PrepareUpload(size_t bytes)
{
	auto commands = fb->GetCommands();
	auto& upload = Uploads[commands->GetFrameSlot() % 2];
	if (upload.Frame != commands->GetCurrentFrame())
	{
		upload.Frame = commands->GetCurrentFrame();
		upload.Used = 0;
	}
	if (!upload.Buffer || upload.Used + bytes > upload.Buffer->size)
	{
		RetireSet(upload);
		if (upload.Buffer)
		{
			upload.Buffer->Unmap();
			commands->DrawDeleteList->Add(std::move(upload.Buffer));
		}
		const size_t size = std::max(bytes + bytes / 2, size_t(1) << 20);
		upload.Buffer = BufferBuilder().Usage(VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU)
			.Size(size).DebugName("BakedAOUpload").Create(fb->device.get());
		upload.Mapped = static_cast<uint8_t*>(upload.Buffer->Map(0, size));
		upload.Used = 0;
	}
	if (!upload.Set)
	{
		upload.Pool = DescriptorPoolBuilder().AddPoolSize(VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3).AddPoolSize(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1).MaxSets(1)
			.DebugName("BakedAOPool").Create(fb->device.get());
		upload.Set = upload.Pool->allocate(SetLayout.get());
		WriteDescriptors()
			.AddBuffer(upload.Set.get(), 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, Nodes.get())
			.AddBuffer(upload.Set.get(), 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, Triangles.get())
			.AddBuffer(upload.Set.get(), 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, upload.Buffer.get())
			.AddStorageImage(upload.Set.get(), 3, fb->GetTextureManager()->Lightmap.View.get(), VK_IMAGE_LAYOUT_GENERAL)
			.Execute(fb->device.get());
	}
	return upload;
}

bool VkBakedAO::Trace(const FBakedAOTrace& trace)
{
	if (!trace.Nodes && !Nodes) return false;
	try
	{
		if (!Pipeline) CreatePipeline();
		auto commands = fb->GetCommands();
		auto cmd = commands->GetTransferCommands();
		if (trace.Nodes) UploadTree(trace);
		const size_t texelBytes = size_t(trace.TexelCount) * 5 * sizeof(uint32_t);
		size_t bytes = texelBytes;
		for (const auto& write : trace.Writes) bytes += write.Bytes;
		auto& upload = PrepareUpload(bytes);
		const uint32_t base = uint32_t(upload.Used / sizeof(uint32_t));
		if (texelBytes) memcpy(upload.Mapped + upload.Used, trace.Texels, texelBytes);
		upload.Used += texelBytes;
		if (!trace.Writes.empty())
		{
			PipelineBarrier()
				.AddMemory(VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT)
				.Execute(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			std::vector<VkBufferCopy> copies[2];
			for (const auto& write : trace.Writes)
			{
				memcpy(upload.Mapped + upload.Used, write.Data, write.Bytes);
				copies[write.Triangles].push_back({ upload.Used, write.Offset, write.Bytes });
				upload.Used += write.Bytes;
			}
			if (!copies[0].empty()) cmd->copyBuffer(upload.Buffer->buffer, Nodes->buffer, uint32_t(copies[0].size()), copies[0].data());
			if (!copies[1].empty()) cmd->copyBuffer(upload.Buffer->buffer, Triangles->buffer, uint32_t(copies[1].size()), copies[1].data());
		}
		if (!trace.Writes.empty() || trace.Nodes)
		{
			PipelineBarrier()
				.AddMemory(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT)
				.Execute(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		}
		if (!trace.TexelCount) return true;
		auto image = fb->GetTextureManager()->Lightmap.Image.get();
		PipelineBarrier()
			.AddImage(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
				VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, Layers)
			.Execute(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
		const FBakedAOPush push = { trace.TexelCount, base, trace.PoolRoot, 0, trace.Radius, trace.Strength, trace.Exponent, trace.Bias };
		cmd->bindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, Pipeline.get());
		cmd->bindDescriptorSet(VK_PIPELINE_BIND_POINT_COMPUTE, PipelineLayout.get(), 0, upload.Set.get());
		cmd->pushConstants(PipelineLayout.get(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
		cmd->dispatch((trace.TexelCount + 63) / 64, 1, 1);
		PipelineBarrier()
			.AddImage(image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
				VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, Layers)
			.Execute(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		return true;
	}
	catch (const CVulkanError& error)
	{
		Printf("Baked AO failed: %s\n", error.what());
		return false;
	}
}
