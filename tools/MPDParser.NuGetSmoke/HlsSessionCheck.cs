using System.Collections.Concurrent;
using System.Text;
using MPDParser.C;

internal static class HlsSessionCheck
{
    private const string MasterUrl = "https://strm.yandex.ru/asset/master.m3u8";
    private const string VideoUrl = "https://strm.yandex.ru/asset/video.m3u8?sid=x";
    private const string AlternateUrl = VideoUrl + "&redundant=1";
    private const string ExtraUrl = "https://strm.yandex.ru/asset/extra.m3u8";
    private const string Master = """
        #EXTM3U
        #EXT-X-DEFINE:NAME="clip",VALUE="test"
        #EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="embedded",NAME="Primary",DEFAULT=YES,AUTOSELECT=YES
        #EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="extra",NAME="Extra",URI="extra.m3u8"
        #EXT-X-STREAM-INF:BANDWIDTH=2000000,AUDIO="embedded",RESOLUTION=1920x1080,CODECS="avc1.640028,mp4a.40.2"
        video.m3u8?sid=x
        #EXT-X-STREAM-INF:BANDWIDTH=2000000,AUDIO="embedded",RESOLUTION=1920x1080,CODECS="avc1.640028,mp4a.40.2"
        video.m3u8?sid=x&redundant=1
        """;
    private const string Video = """
        #EXTM3U
        #EXT-X-TARGETDURATION:4
        #EXT-X-PLAYLIST-TYPE:VOD
        #EXT-X-DEFINE:IMPORT="clip"
        #EXT-X-MAP:URI="init.mp4"
        #EXTINF:4,
        {$clip}.m4s
        #EXT-X-ENDLIST
        """;
    private const string Audio = """
        #EXTM3U
        #EXT-X-TARGETDURATION:4
        #EXT-X-PLAYLIST-TYPE:VOD
        #EXTINF:4,
        audio.aac
        #EXT-X-ENDLIST
        """;

    public static async Task RunAsync()
    {
        var clock = new TestClock();
        var loads = new ConcurrentDictionary<string, int>(StringComparer.Ordinal);
        var videoStarted = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var audioStarted = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var release = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);

        async ValueTask<HlsManifestResponse> Fetch(string url, CancellationToken token)
        {
            var attempt = loads.AddOrUpdate(url, 1, (_, value) => value + 1);
            if (url == VideoUrl && attempt == 1)
            {
                videoStarted.TrySetResult();
                await release.Task.WaitAsync(token).ConfigureAwait(false);
            }
            if (url == ExtraUrl)
                audioStarted.TrySetResult();
            var content = url switch
            {
                MasterUrl => Master,
                VideoUrl or AlternateUrl => Video,
                ExtraUrl => Audio,
                _ => throw new InvalidOperationException("Unexpected playlist request.")
            };
            var effective = url == AlternateUrl ? "https://backup.example/asset/video.m3u8" : url;
            return new HlsManifestResponse(Encoding.UTF8.GetBytes(content), effective);
        }

        var session = await HlsSession.OpenAsync(MasterUrl, Fetch, new()
        {
            ManifestTtl = TimeSpan.FromSeconds(10),
            MediaTtl = TimeSpan.FromSeconds(2),
            TimeProvider = clock,
            MaxParallelLoads = 2
        }).ConfigureAwait(false);
        await using var lifetime = session.ConfigureAwait(false);

        var catalog = await session.GetCatalogAsync().ConfigureAwait(false);
        Check(catalog.Tracks.Count == 3 && loads.Count == 1, "Opening fetches just the master.");
        var video = catalog.Tracks.Single(t => t.Kind == HlsTrackKind.Variant);
        var embedded = catalog.Tracks.Single(t => t.IsEmbedded);
        var extra = catalog.Tracks.Single(t => t.Name == "Extra");
        Check(video.Height == 1080 && video.SourceCount == 2 && video.RelatedTrackIds.Contains(embedded.Id),
            "1080p with an embedded track and two delivery sources.");

        var pending = session.LoadAsync(catalog, [video.Id, embedded.Id, extra.Id]).AsTask();
        try
        {
            await Task.WhenAll(videoStarted.Task, audioStarted.Task).WaitAsync(TimeSpan.FromSeconds(10)).ConfigureAwait(false);
        }
        finally
        {
            release.TrySetResult();
        }
        var selected = await pending.ConfigureAwait(false);
        Check(selected.Count == 3 && ReferenceEquals(selected[0].Playlist, selected[1].Playlist) &&
            selected[0].Playlist.Segments[0].Url == "https://strm.yandex.ru/asset/test.m4s" &&
            selected[0].Playlist.Maps[0].Url == "https://strm.yandex.ru/asset/init.mp4",
            "The embedded audio shares the parsed video playlist and only the extra audio is fetched.");
        Check(loads[VideoUrl] == 1 && loads[ExtraUrl] == 1 && !loads.ContainsKey(AlternateUrl), "Lazy selection.");

        var failed = selected[0];
        var retry = await session.RetrySourceAsync(catalog, video.Id, failed.SourceId,
            new HlsSegmentPosition(0, 0)).ConfigureAwait(false);
        Check(retry?.Segment?.Url == "https://backup.example/asset/test.m4s" && retry.Track.SourceId != failed.SourceId,
            "The fallback is resolved against its own effective URL.");
        await session.LoadAsync(catalog, [video.Id, extra.Id]).ConfigureAwait(false);
        Check(loads[AlternateUrl] == 1 && loads[ExtraUrl] == 1, "Fresh child manifests are reused.");
        var refreshedMedia = await session.RefreshMediaAsync(catalog, video.Id).ConfigureAwait(false);
        Check(refreshedMedia.SourceId == retry!.Track.SourceId && loads[AlternateUrl] == 2 && loads[ExtraUrl] == 1,
            "Refreshing a track reloads only its active source.");
        clock.Advance(TimeSpan.FromSeconds(2));
        await session.LoadAsync(catalog, [video.Id, extra.Id]).ConfigureAwait(false);
        Check(loads[AlternateUrl] == 3 && loads[ExtraUrl] == 2 && loads[MasterUrl] == 1 &&
            session.CatalogTimeRemaining == TimeSpan.FromSeconds(8), "Media TTL is independent.");

        clock.Advance(TimeSpan.FromSeconds(8));
        Check(session.IsCatalogExpired, "The master expires at its TTL boundary.");
        var renewed = await session.GetCatalogAsync().ConfigureAwait(false);
        Check(renewed.Generation != catalog.Generation && loads[MasterUrl] == 2, "Expiry refreshes master on demand.");
        try
        {
            await session.LoadAsync(catalog, [video.Id]).ConfigureAwait(false);
            throw new InvalidOperationException("Stale selection unexpectedly loaded.");
        }
        catch (HlsCatalogExpiredException)
        {
        }
        var forced = await session.RefreshAsync().ConfigureAwait(false);
        Check(forced.Generation != renewed.Generation && loads[MasterUrl] == 3, "Explicit refresh.");
        using var canceled = new CancellationTokenSource();
        canceled.Cancel();
        try
        {
            await session.GetCatalogAsync(canceled.Token).ConfigureAwait(false);
            throw new InvalidOperationException("Cancellation unexpectedly succeeded.");
        }
        catch (OperationCanceledException)
        {
        }
        Check(loads[MasterUrl] == 3, "Canceled operations avoid requests.");
        await CheckMediaRootAsync().ConfigureAwait(false);
        await CheckCloseCancelsAsync().ConfigureAwait(false);
        Console.WriteLine("NuGet HLS session selection, fallback, expiry, refresh and cancellation passed.");
    }

    private static async Task CheckMediaRootAsync()
    {
        int requests = 0;
        var session = await HlsSession.OpenAsync(ExtraUrl, (url, _) =>
        {
            requests++;
            return ValueTask.FromResult(new HlsManifestResponse(Encoding.UTF8.GetBytes(Audio), url));
        }).ConfigureAwait(false);
        await using var lifetime = session.ConfigureAwait(false);
        var catalog = await session.GetCatalogAsync().ConfigureAwait(false);
        var loaded = await session.LoadAsync(catalog, [0]).ConfigureAwait(false);
        Check(requests == 1 && catalog.Tracks.Count == 1 &&
            loaded[0].Playlist.Segments[0].Url == "https://strm.yandex.ru/asset/audio.aac", "Direct media playlist.");
    }

    private static async Task CheckCloseCancelsAsync()
    {
        var started = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var session = await HlsSession.OpenAsync(MasterUrl, async (url, token) =>
        {
            if (url == MasterUrl)
                return new HlsManifestResponse(Encoding.UTF8.GetBytes(Master), url);
            started.TrySetResult();
            await Task.Delay(Timeout.InfiniteTimeSpan, token).ConfigureAwait(false);
            throw new InvalidOperationException("Expected the in-flight loader to be cancelled.");
        }).ConfigureAwait(false);
        await using var lifetime = session.ConfigureAwait(false);
        var catalog = await session.GetCatalogAsync().ConfigureAwait(false);
        var video = catalog.Tracks.Single(t => t.Kind == HlsTrackKind.Variant);
        var pending = session.LoadAsync(catalog, [video.Id]).AsTask();
        await started.Task.WaitAsync(TimeSpan.FromSeconds(10)).ConfigureAwait(false);
        await session.DisposeAsync().AsTask().WaitAsync(TimeSpan.FromSeconds(10)).ConfigureAwait(false);
        try
        {
            await pending.ConfigureAwait(false);
            throw new InvalidOperationException("Closing a session left an in-flight load running.");
        }
        catch (OperationCanceledException)
        {
        }
    }

    private static void Check(bool condition, string message)
    {
        if (!condition)
            throw new InvalidOperationException(message);
    }

    private sealed class TestClock : TimeProvider
    {
        private long ticks;
        public override long TimestampFrequency => TimeSpan.TicksPerSecond;
        public override long GetTimestamp() => ticks;
        public override DateTimeOffset GetUtcNow() => DateTimeOffset.UnixEpoch.AddTicks(ticks);
        public void Advance(TimeSpan value) => ticks += value.Ticks;
    }
}
