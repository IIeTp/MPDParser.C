using System.Runtime.InteropServices;

internal static class Program
{
    [DllImport("mpdparser_c", CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
    private static extern int mpd_validate_utf8([In] byte[] input, int length);

    private static async Task Main(string[] args)
    {
        string runtimeIdentifier = RuntimeInformation.RuntimeIdentifier;
        if (args.Length != 1 || args[0] != runtimeIdentifier)
        {
            throw new InvalidOperationException($"Unexpected .NET runtime {runtimeIdentifier}.");
        }

        byte[] valid = [0x61, 0xC3, 0xA9, 0xF0, 0x9F, 0x8E, 0xA5];
        byte[] truncated = [0x61, 0xC3];
        if (mpd_validate_utf8(valid, valid.Length) != 0 ||
            mpd_validate_utf8(truncated, truncated.Length) != -1)
        {
            throw new InvalidOperationException("The packaged library returned unexpected UTF-8 validation results.");
        }

        Console.WriteLine($"NuGet P/Invoke check passed on {runtimeIdentifier}.");
        await HlsSessionCheck.RunAsync().ConfigureAwait(false);
    }
}
