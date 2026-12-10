using System.Net.Http;

namespace MPDParser.C;

public sealed class HlsSession : IAsyncDisposable
{
    private readonly string url;
    private readonly HlsManifestLoader loader;
    private readonly HlsSessionOptions options;
    private readonly SemaphoreSlim operations = new(1, 1);
    private readonly CancellationTokenSource lifetime = new();
    private readonly CancellationToken lifetimeToken;
    private readonly Dictionary<string, CachedMedia> media = new(StringComparer.Ordinal);
    private State? current;
    private int disposed;

    private HlsSession(string url, HlsManifestLoader loader, HlsSessionOptions options)
    {
        this.url = url;
        this.loader = loader;
        this.options = options;
        lifetimeToken = lifetime.Token;
    }

    public static async ValueTask<HlsSession> OpenAsync(string url, HlsManifestLoader loader,
        HlsSessionOptions? options = null, CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(loader);
        if (!Uri.TryCreate(url, UriKind.Absolute, out _))
            throw new ArgumentException("Supply an absolute manifest URL.", nameof(url));
        options ??= new();
        Validate(options);

        var session = new HlsSession(url, loader, options);
        try
        {
            await session.RefreshAsync(cancellationToken).ConfigureAwait(false);
            return session;
        }
        catch
        {
            await session.DisposeAsync().ConfigureAwait(false);
            throw;
        }
    }

    public TimeSpan CatalogTimeRemaining
    {
        get
        {
            if (Volatile.Read(ref current) is not { } state)
                return TimeSpan.Zero;
            var ttl = options.ManifestTtl;
            if (ttl == Timeout.InfiniteTimeSpan)
                return ttl;
            var elapsed = options.TimeProvider.GetElapsedTime(state.Timestamp);
            return elapsed >= ttl ? TimeSpan.Zero : ttl - elapsed;
        }
    }

    public bool IsCatalogExpired => CatalogTimeRemaining == TimeSpan.Zero;

    public ValueTask<HlsCatalog> GetCatalogAsync(CancellationToken cancellationToken = default) =>
        RunAsync(async token => current is { } state && !Expired(state.Timestamp, options.ManifestTtl)
            ? state.Catalog : await ReadCatalogAsync(token).ConfigureAwait(false), cancellationToken);

    public ValueTask<HlsCatalog> RefreshAsync(CancellationToken cancellationToken = default) =>
        RunAsync(ReadCatalogAsync, cancellationToken);

    /// <summary>Reloads the active source of one track, including live playlists.</summary>
    public ValueTask<HlsLoadedTrack> RefreshMediaAsync(HlsCatalog catalog, int trackId,
        CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(catalog);
        return RunAsync(async token =>
        {
            var state = RequireCurrent(catalog);
            var track = GetTrack(state, trackId);
            if (track.IsEmbedded)
                throw new ArgumentException("Refresh the selected variant that carries the embedded track.", nameof(trackId));
            var source = state.ActiveSources[trackId];
            var address = state.Native.IsMaster ? state.Native.GetSourceUrl(source, trackId) : url;
            var refreshed = await FetchMediaAsync(address, state.Native, token).ConfigureAwait(false);
            token.ThrowIfCancellationRequested();
            Store(address, refreshed);
            return new HlsLoadedTrack(trackId, source, refreshed.Playlist);
        }, cancellationToken);
    }

    /// <summary>Loads the explicitly selected tracks in the supplied order.</summary>
    public ValueTask<IReadOnlyList<HlsLoadedTrack>> LoadAsync(
        HlsCatalog catalog, IReadOnlyList<int> trackIds, CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(catalog);
        ArgumentNullException.ThrowIfNull(trackIds);
        var selection = trackIds.ToArray();
        return RunAsync(token => LoadCoreAsync(RequireCurrent(catalog), selection, token), cancellationToken);
    }

    /// <summary>Loads an alternative for one source. A matched segment is optional.</summary>
    public ValueTask<HlsRetryResult?> RetrySourceAsync(HlsCatalog catalog, int trackId, int failedSourceId,
        HlsSegmentPosition? position = null, CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(catalog);
        return RunAsync(token => RetryCoreAsync(RequireCurrent(catalog), trackId, failedSourceId, position, token),
            cancellationToken);
    }

    public async ValueTask DisposeAsync()
    {
        if (Interlocked.Exchange(ref disposed, 1) != 0)
            return;

        try
        {
            await lifetime.CancelAsync().ConfigureAwait(false);
        }
        finally
        {
            await operations.WaitAsync().ConfigureAwait(false);
            Volatile.Write(ref current, null);
            media.Clear();
            operations.Release();
            lifetime.Dispose();
        }
    }

    private async ValueTask<T> RunAsync<T>(Func<CancellationToken, ValueTask<T>> action, CancellationToken token)
    {
        ObjectDisposedException.ThrowIf(Volatile.Read(ref disposed) != 0, this);
        using var linked = CancellationTokenSource.CreateLinkedTokenSource(token, lifetimeToken);
        await operations.WaitAsync(linked.Token).ConfigureAwait(false);
        try
        {
            linked.Token.ThrowIfCancellationRequested();
            return await action(linked.Token).ConfigureAwait(false);
        }
        finally
        {
            operations.Release();
        }
    }

    private async ValueTask<HlsCatalog> ReadCatalogAsync(CancellationToken token)
    {
        var response = await FetchAsync(url, token).ConfigureAwait(false);
        var native = HlsNative.ReadCatalog(response, options.MaxManifestBytes);
        var initial = native.IsMaster ? null : HlsNative.ReadMedia(response, native.Variables, options.MaxManifestBytes);
        token.ThrowIfCancellationRequested();

        var generation = current is null ? 1 : checked(current.Catalog.Generation + 1);
        var catalog = new HlsCatalog(generation, response.EffectiveUrl, options.TimeProvider.GetUtcNow(),
            options.ManifestTtl, native.Tracks);
        var state = new State(catalog, native, options.TimeProvider.GetTimestamp());
        media.Clear();
        if (initial is not null)
            Store(url, new(initial, state.Timestamp, MediaTtl(initial)));
        Volatile.Write(ref current, state);
        return catalog;
    }

    private State RequireCurrent(HlsCatalog catalog)
    {
        var state = current;
        if (state is null || !ReferenceEquals(state.Catalog, catalog) || Expired(state.Timestamp, options.ManifestTtl))
            throw new HlsCatalogExpiredException();
        return state;
    }

    private async ValueTask<IReadOnlyList<HlsLoadedTrack>> LoadCoreAsync(
        State state, int[] selection, CancellationToken token)
    {
        var chosen = new HlsTrack[selection.Length];
        for (int i = 0; i < chosen.Length; i++)
            chosen[i] = GetTrack(state, selection[i]);

        var paths = new string[chosen.Length];
        var sources = new int[chosen.Length];
        var playlistUrls = new Dictionary<int, string>();
        for (int i = 0; i < chosen.Length; i++)
        {
            var owner = chosen[i].IsEmbedded ? FindEmbeddedOwner(chosen[i].Id, chosen) : chosen[i];
            var source = state.ActiveSources[owner.Id];
            if (!playlistUrls.TryGetValue(source, out var address))
            {
                address = state.Native.IsMaster ? state.Native.GetSourceUrl(source, owner.Id) : url;
                playlistUrls.Add(source, address);
            }
            sources[i] = source;
            paths[i] = address;
        }

        using var parallel = new SemaphoreSlim(options.MaxParallelLoads);
        var requests = new Dictionary<string, Task<CachedMedia>>(StringComparer.Ordinal);
        foreach (var path in paths)
        {
            if (requests.ContainsKey(path))
                continue;
            requests.Add(path, TryCached(path, out var cached)
                ? Task.FromResult(cached) : FetchLimitedAsync(path, state.Native, parallel, token));
        }

        await Task.WhenAll(requests.Values).ConfigureAwait(false);
        token.ThrowIfCancellationRequested();

        foreach (var (path, request) in requests)
            Store(path, request.Result);

        var results = new HlsLoadedTrack[chosen.Length];
        for (int i = 0; i < results.Length; i++)
            results[i] = new HlsLoadedTrack(chosen[i].Id, sources[i], requests[paths[i]].Result.Playlist);
        return Array.AsReadOnly(results);
    }

    private async Task<CachedMedia> FetchLimitedAsync(string path, HlsNative.Catalog native,
        SemaphoreSlim gate, CancellationToken token)
    {
        await gate.WaitAsync(token).ConfigureAwait(false);
        try
        {
            return await FetchMediaAsync(path, native, token).ConfigureAwait(false);
        }
        finally
        {
            gate.Release();
        }
    }

    private async ValueTask<HlsRetryResult?> RetryCoreAsync(State state, int trackId, int failedSourceId,
        HlsSegmentPosition? position, CancellationToken token)
    {
        var track = GetTrack(state, trackId);
        if (track.IsEmbedded)
            throw new ArgumentException("Retry the selected variant that carries the embedded track.", nameof(trackId));
        if (!state.Native.OwnsSource(trackId, failedSourceId))
            throw new ArgumentException("The failed source belongs to a different track.", nameof(failedSourceId));

        var active = state.ActiveSources[trackId];
        if (active != failedSourceId)
            return await ReadAlternativeAsync(state, trackId, active, position, token).ConfigureAwait(false);

        Exception? lastError = null;
        for (int source = state.Native.NextSource(failedSourceId); source >= 0; source = state.Native.NextSource(source))
        {
            try
            {
                var result = await ReadAlternativeAsync(state, trackId, source, position, token).ConfigureAwait(false);
                if (position is null || result.Segment is not null)
                    state.ActiveSources[trackId] = source;
                return result;
            }
            catch (Exception failure) when (!token.IsCancellationRequested &&
                failure is HttpRequestException or IOException or InvalidDataException or TimeoutException or OperationCanceledException)
            {
                lastError = failure;
            }
        }

        token.ThrowIfCancellationRequested();
        if (lastError is not null)
            throw new IOException("The available HLS alternatives failed.", lastError);
        return null;
    }

    private async ValueTask<HlsRetryResult> ReadAlternativeAsync(State state, int track, int source,
        HlsSegmentPosition? position, CancellationToken token)
    {
        var address = state.Native.IsMaster ? state.Native.GetSourceUrl(source, track) : url;
        var cached = TryCached(address, out var entry)
            ? entry : await FetchMediaAsync(address, state.Native, token).ConfigureAwait(false);
        token.ThrowIfCancellationRequested();
        Store(address, cached);
        return new HlsRetryResult(new HlsLoadedTrack(track, source, cached.Playlist),
            position is { } point ? cached.Playlist.FindSegment(point) : null);
    }

    private async ValueTask<CachedMedia> FetchMediaAsync(string address, HlsNative.Catalog native, CancellationToken token)
    {
        var response = await FetchAsync(address, token).ConfigureAwait(false);
        var playlist = HlsNative.ReadMedia(response, native.Variables, options.MaxManifestBytes);
        return new CachedMedia(playlist, options.TimeProvider.GetTimestamp(), MediaTtl(playlist));
    }

    private async ValueTask<HlsManifestResponse> FetchAsync(string address, CancellationToken token)
    {
        token.ThrowIfCancellationRequested();
        var result = await loader(address, token).ConfigureAwait(false);
        token.ThrowIfCancellationRequested();
        if (result?.Utf8 is not { Length: > 0 } utf8 || utf8.Length > options.MaxManifestBytes ||
            !Uri.TryCreate(result.EffectiveUrl, UriKind.Absolute, out _))
            throw new InvalidDataException("The loader must return a bounded UTF-8 playlist and an absolute effective URL.");
        return result;
    }

    private bool TryCached(string address, out CachedMedia cached)
    {
        if (media.TryGetValue(address, out cached) && !Expired(cached.Timestamp, cached.Ttl))
            return true;
        media.Remove(address);
        return false;
    }

    private void Store(string address, CachedMedia cached)
    {
        if (options.MaxCachedPlaylists == 0 || cached.Ttl == TimeSpan.Zero)
            return;
        if (!media.ContainsKey(address) && media.Count >= options.MaxCachedPlaylists)
            media.Remove(media.MinBy(item => item.Value.Timestamp).Key);
        media[address] = cached;
    }

    private TimeSpan MediaTtl(HlsMediaPlaylist playlist)
    {
        if (options.MediaTtl is { } ttl)
            return ttl;
        if (playlist.EndList)
            return options.ManifestTtl;
        var target = Math.Max(1, playlist.TargetDuration);
        return TimeSpan.FromSeconds(playlist.PartTarget > 0 && playlist.PartTarget <= target
            ? playlist.PartTarget : target / 2.0);
    }

    private bool Expired(long timestamp, TimeSpan ttl) =>
        ttl != Timeout.InfiniteTimeSpan && options.TimeProvider.GetElapsedTime(timestamp) >= ttl;

    private static HlsTrack GetTrack(State state, int index) =>
        (uint)index < state.Catalog.Tracks.Count ? state.Catalog.Tracks[index] :
            throw new ArgumentOutOfRangeException(nameof(index), "The HLS track does not occur in this catalog.");

    private static HlsTrack FindEmbeddedOwner(int id, HlsTrack[] selection)
    {
        HlsTrack? owner = null;
        foreach (var track in selection)
        {
            if (track.IsEmbedded || !track.RelatedTrackIds.Contains(id))
                continue;
            if (owner is not null && owner.Id != track.Id)
                throw new ArgumentException("An embedded track requires one selected parent variant.", nameof(selection));
            owner = track;
        }
        return owner ?? throw new ArgumentException("Select the variant that carries the embedded track.", nameof(selection));
    }

    private static void Validate(HlsSessionOptions options)
    {
        ArgumentNullException.ThrowIfNull(options.TimeProvider);
        if (options.ManifestTtl <= TimeSpan.Zero && options.ManifestTtl != Timeout.InfiniteTimeSpan)
            throw new ArgumentOutOfRangeException(nameof(options), "ManifestTtl must be positive or infinite.");
        if (options.MediaTtl < TimeSpan.Zero && options.MediaTtl != Timeout.InfiniteTimeSpan)
            throw new ArgumentOutOfRangeException(nameof(options), "MediaTtl must be nonnegative or infinite.");
        ArgumentOutOfRangeException.ThrowIfLessThan(options.MaxParallelLoads, 1);
        ArgumentOutOfRangeException.ThrowIfNegative(options.MaxCachedPlaylists);
        ArgumentOutOfRangeException.ThrowIfLessThan(options.MaxManifestBytes, 1);
    }

    private sealed class State(HlsCatalog catalog, HlsNative.Catalog native, long timestamp)
    {
        public HlsCatalog Catalog { get; } = catalog;
        public HlsNative.Catalog Native { get; } = native;
        public long Timestamp { get; } = timestamp;
        public int[] ActiveSources { get; } = native.Tracks.Select(track => track.PrimarySourceId).ToArray();
    }

    private readonly record struct CachedMedia(HlsMediaPlaylist Playlist, long Timestamp, TimeSpan Ttl);
}
