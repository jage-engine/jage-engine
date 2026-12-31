// A C# component whose angle field wraps every 360 degrees (manual 03, the period hint): the unit's load registers the period.
using Jage;

namespace ServicesFixture
{
    [Component("SvHeading")]
    public partial struct SvHeading
    {
        [Replicated, Period(360)] public float yaw;
    }
}
