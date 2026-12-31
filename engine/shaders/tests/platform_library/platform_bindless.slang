// Smallest platform descriptor fetch (Slang user guide custom-fetch example); only GLSL output uses it.
module platform_bindless;

[vk::binding(7, 3)]
__DynamicResource<__DynamicResourceKind.General> gFixtureResources[];
[vk::binding(8, 3)]
__DynamicResource<__DynamicResourceKind.Sampler> gFixtureSamplers[];

export T getDescriptorFromHandle<T>(DescriptorHandle<T> handle) where T : IOpaqueDescriptor
{
    __target_switch
    {
    case glsl:
        if (T.kind == DescriptorKind.Sampler)
            return gFixtureSamplers[((uint2)handle).x].asOpaqueDescriptor<T>();
        else
            return gFixtureResources[((uint2)handle).x].asOpaqueDescriptor<T>();
    default:
        return defaultGetDescriptorFromHandle(handle);
    }
}
