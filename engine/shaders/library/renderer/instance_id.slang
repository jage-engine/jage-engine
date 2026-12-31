// SV_JageInstance: an instance index holding the draw's first instance (Vulkan InstanceIndex, Metal instance_id); D3D12 adds it in the push block.
#ifndef SV_JageInstance
#if JAGE_VULKAN_BINDINGS || JAGE_BINDLESS_NATIVE_HANDLES || JAGE_BINDLESS_SLOTS
#define SV_JageInstance SV_VulkanInstanceID
#else
#define SV_JageInstance SV_InstanceID
#endif
#endif
