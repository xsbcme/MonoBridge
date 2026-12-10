namespace Owned
{
    public sealed class Box
    {
        public int Number = 17;
    }

    public static class LifecycleFixture
    {
        public static Box Create() { return new Box(); }
    }
}
