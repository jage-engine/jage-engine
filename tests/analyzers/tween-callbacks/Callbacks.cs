using Jage;
using Jage.Tweens;

namespace TweenCallbacks
{
    public sealed class BadHelper
    {
        private int _count;

        private void OnInstanceDone() => _count++;

        public void BadCallbacks(Entity e)
        {
            int local = 0;
            Tween.Move(e, new Vec3(1, 0, 0), 0.5f).OnComplete(() => local++);
            Tween.Move(e, new Vec3(2, 0, 0), 0.5f).OnUpdate(() => _count++);
            Tweens.Delay(0.5f, () => local++);
            Tween.Move(e, new Vec3(3, 0, 0), 0.5f).OnKill(OnInstanceDone);
            Tweens.Delay(0.5f, OnInstanceDone);
        }
    }
}
