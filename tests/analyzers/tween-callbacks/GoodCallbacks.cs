using Jage;
using Jage.Tweens;

namespace TweenCallbacks
{
    public sealed class Box
    {
        public int Hits;
    }

    public sealed class GoodHelper
    {
        private static void OnStaticDone() { }

        public void GoodCallbacks(Entity e, Box box)
        {
            Tween.Move(e, new Vec3(1, 0, 0), 0.5f)
                .OnComplete(box, static b => b.Hits++)
                .OnKill(static () => { })
                .OnPause(OnStaticDone);
            Tweens.Delay(0.5f, box, static b => b.Hits++);
            Tweens.Delay(0.5f, OnStaticDone);
        }
    }
}
