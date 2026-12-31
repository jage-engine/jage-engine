// source: own, manual 56 "Engine reference"
#if JAGE_ENGINE_SERVICES
using Jage.Components;
using Jage.Rendering;

namespace Jage.Video
{
    public static class Movies
    {
        public static void Play(World world, Entity entity, string file, bool loop = false, float volume = 1, string bus = "", string alias = "")
        {
            ref var v = ref world.GetOrAdd<VideoPlayer>(entity);
            v = new VideoPlayer {
                file = EngineMemory.Intern(file), playing = true, loop = loop, volume = volume,
                bus = EngineMemory.Intern(bus), alias = EngineMemory.Intern(alias), play_serial = v.play_serial + 1
            };
        }

        public static Texture? Picture(World world, Entity entity)
        {
            ulong id = world.Get<VideoPlayer>(entity).texture;
            if (id == 0) return null;
            return Texture.Known.TryGetValue(id, out var texture) ? texture : Texture.Known[id] = new Texture(id);
        }

        public static void Seek(World world, Entity entity, float seconds)
        {
            ref var v = ref world.Get<VideoPlayer>(entity);
            v.seek_seconds = seconds;
            ++v.seek_serial;
        }

        public static void Stop(World world, Entity entity) => world.Get<VideoPlayer>(entity).playing = false;
    }
}
#endif
