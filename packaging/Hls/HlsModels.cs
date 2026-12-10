namespace MPDParser.C;

/// <summary>The loader transfers ownership of the UTF-8 bytes to the session.</summary>
public sealed record HlsManifestResponse(byte[] Utf8, string EffectiveUrl);

public delegate ValueTask<HlsManifestResponse> HlsManifestLoader(string url, CancellationToken cancellationToken);

public sealed record HlsSessionOptions
{
    public TimeSpan ManifestTtl { get; init; } = TimeSpan.FromMinutes(5);
    public TimeSpan? MediaTtl { get; init; }
    public int MaxParallelLoads { get; init; } = 4;
    public int MaxCachedPlaylists { get; init; } = 8;
    public int MaxManifestBytes { get; init; } = 16 * 1024 * 1024;
    public TimeProvider TimeProvider { get; init; } = TimeProvider.System;
}

public enum HlsTrackKind
{
    Unknown,
    Variant,
    IFrame,
    Audio,
    Video,
    Subtitles,
    ClosedCaptions
}

public sealed record HlsTrack(
    int Id,
    HlsTrackKind Kind,
    string? Name,
    string? Language,
    string? GroupId,
    string? Codecs,
    int Width,
    int Height,
    int Bandwidth,
    bool IsEmbedded,
    int PrimarySourceId,
    int SourceCount,
    IReadOnlyList<int> RelatedTrackIds,
    IReadOnlyDictionary<string, string> Attributes);

public sealed class HlsCatalog
{
    internal HlsCatalog(long generation, string effectiveUrl, DateTimeOffset loadedAt, TimeSpan ttl, HlsTrack[] tracks)
    {
        Generation = generation;
        EffectiveUrl = effectiveUrl;
        LoadedAt = loadedAt;
        Ttl = ttl;
        Tracks = Array.AsReadOnly(tracks);
    }

    public long Generation { get; }
    public string EffectiveUrl { get; }
    public DateTimeOffset LoadedAt { get; }
    public TimeSpan Ttl { get; }
    public IReadOnlyList<HlsTrack> Tracks { get; }
}

public sealed class HlsCatalogExpiredException()
    : InvalidOperationException("The selected HLS catalog has expired or been replaced. Get the current catalog and select tracks from it.");

public readonly record struct HlsByteRange(long Start, long End);
public readonly record struct HlsSegmentPosition(double Seconds, int Discontinuity, long? ProgramDateTimeUtcTicks = null);

public sealed record HlsSegment(
    string Url, double StartSeconds, double DurationSeconds, long Sequence, int Discontinuity, int PartIndex,
    long? ProgramDateTimeUtcTicks, HlsByteRange? Range, bool IsGap, bool IsIndependent, bool IsSuperseded,
    int InitializationIndex, int KeyIndex);

public sealed record HlsInitialization(string Url, HlsByteRange? Range, int KeyIndex);
public sealed record HlsKey(
    string? Method, string? Uri, string? Format, string? FormatVersions, string? Id, string? RawIv, string? InlinePayload);
public sealed record HlsPlaylistDeclaration(
    int Kind, string? Attributes, string? Id, string? Url, long LastMediaSequence, long LastPart);

public sealed record HlsMediaPlaylist(
    string EffectiveUrl, string? PlaylistType, int TargetDuration, double PartTarget, long MediaSequence,
    double DurationSeconds, bool EndList, IReadOnlyList<HlsSegment> Segments, IReadOnlyList<HlsSegment> Parts,
    IReadOnlyList<HlsInitialization> Maps, IReadOnlyList<HlsKey> Keys, IReadOnlyList<HlsPlaylistDeclaration> Declarations,
    int DiscontinuitySequence, long SkippedSegments, string? RemovedDateRanges, double HoldBack, double PartHoldBack,
    double CanSkipUntil, uint LiveFlags)
{
    internal HlsSegment? FindSegment(HlsSegmentPosition position)
    {
        foreach (var segment in Segments)
        {
            if (segment.IsGap || segment.Discontinuity != position.Discontinuity)
                continue;

            if (position.ProgramDateTimeUtcTicks is long time)
            {
                if (segment.ProgramDateTimeUtcTicks is long start && time >= start &&
                    (time - start) / (double)TimeSpan.TicksPerSecond < segment.DurationSeconds)
                    return segment;
            }
            else if (PlaylistType == "VOD" && position.Seconds >= segment.StartSeconds &&
                position.Seconds - segment.StartSeconds < segment.DurationSeconds)
            {
                return segment;
            }
        }

        return null;
    }
}

public sealed record HlsLoadedTrack(int TrackId, int SourceId, HlsMediaPlaylist Playlist);
public sealed record HlsRetryResult(HlsLoadedTrack Track, HlsSegment? Segment);
