using Jage.Input;

namespace Jage.Testing
{
    /// <summary>A fixture whose tests inject input: every test starts and ends with nothing injected and a fresh input frame.</summary>
    public abstract class InputFixture
    {
        [SetUp]
        public void ResetInputBefore()
        {
            Input.Input.ResetInjected();
            Input.Input.Update();
        }

        [TearDown]
        public void ResetInputAfter()
        {
            Input.Input.ResetInjected();
            Input.Input.Update();
        }
    }
}
