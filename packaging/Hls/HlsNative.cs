using System.Buffers;
using System.Collections.ObjectModel;
using System.Text;

namespace MPDParser.C;

internal static unsafe partial class HlsNative
{
    private const int Capacity = -2;
    private const int HeaderAndMaster = 3;
    private const int InBand = 18;
    private const int IFrameStream = 17;
    private const uint RangeValid = 1u;
    private static readonly IReadOnlyDictionary<string, string> EmptyAttributes =
        new ReadOnlyDictionary<string, string>(new Dictionary<string, string>());

    internal sealed class Catalog(
        HlsTrack[] tracks, byte[] input, byte[] effectiveUrl, TrackRef[] trackRefs, SourceRef[] sources,
        UrlTemplate[] templates, byte[] urlBytes, VariableValues variables, bool isMaster)
    {
        internal HlsTrack[] Tracks { get; } = tracks;
        internal VariableValues Variables { get; } = variables;
        internal bool IsMaster { get; } = isMaster;

        internal bool OwnsSource(int trackId, int sourceId) => IsMaster
            ? (uint)sourceId < (uint)sources.Length && sources[sourceId].Group == trackId
            : trackId == 0 && sourceId == 0;
        internal int NextSource(int sourceId) => IsMaster ? sources[sourceId].Next : -1;

        internal string GetSourceUrl(int source, int track)
        {
            if (!OwnsSource(track, source))
                throw new ArgumentOutOfRangeException(nameof(source));
            fixed (byte* text = input, baseUrl = effectiveUrl, shared = urlBytes)
            fixed (TrackRef* refs = trackRefs)
            fixed (UrlTemplate* template = &templates[track])
            {
                var master = new Master
                {
                    Document = new Resolved { Playlist = new Document
                    {
                        Source = text, SourceLength = input.Length, Tracks = trackRefs.Length
                    } },
                    Tracks = refs
                };
                byte* buffer = stackalloc byte[1024];
                var effective = new Text(baseUrl, effectiveUrl.Length);
                var urlData = new Text(shared, urlBytes.Length);
                var result = WriteUrl(&master, effective, source, template, urlData, buffer, 1024);
                if (result != Capacity)
                    return Encoding.UTF8.GetString(buffer, Check(result, "write source URL"));

                var required = Check(WriteUrl(&master, effective, source, template, urlData, null, 0), "measure source URL");
                var rented = ArrayPool<byte>.Shared.Rent(required);
                try
                {
                    fixed (byte* bytes = rented)
                        result = WriteUrl(&master, effective, source, template, urlData, bytes, rented.Length);
                    return Encoding.UTF8.GetString(rented, 0, Check(result, "write source URL"));
                }
                finally
                {
                    ArrayPool<byte>.Shared.Return(rented);
                }
            }
        }
    }

    internal static Catalog ReadCatalog(HlsManifestResponse manifest, int maxBytes)
    {
        var effective = Encoding.UTF8.GetBytes(manifest.EffectiveUrl);
        if (!IsMaster(manifest.Utf8))
        {
            var single = new HlsTrack(0, HlsTrackKind.Unknown, null, null, null, null, 0, 0, 0, false, 0, 1, [], EmptyAttributes);
            return new Catalog([single], [], effective, [], [], [], [], VariableValues.Empty, false);
        }

        var (input, variables) = Expand(manifest.Utf8, effective, VariableValues.Empty, maxBytes, collectVariables: true);
        fixed (byte* text = input, url = effective)
        {
            Master measured;
            Check(ReadMaster(text, input.Length, url, effective.Length, null, 0, null, &measured), "measure master");
            var count = measured.Document.Playlist.Tracks;
            var refs = new TrackRef[count];
            var sources = new SourceRef[count];
            var groups = new SourceGroup[count];
            var scratch = ArrayPool<SourceScratch>.Shared.Rent(count);
            try
            {
                fixed (TrackRef* trackRefs = refs)
                fixed (SourceRef* sourceRefs = sources)
                fixed (SourceGroup* groupRefs = groups)
                fixed (SourceScratch* work = scratch)
                {
                    Master master;
                    Check(ReadMaster(text, input.Length, url, effective.Length, trackRefs, count, null, &master), "read master");
                    var address = new Text(url, effective.Length);
                    var groupCount = Check(Group(&master, null, address, groupRefs, sourceRefs, work, count), "group sources");
                    if ((uint)groupCount > (uint)count)
                        throw new InvalidDataException("Invalid HLS track count.");
                    var templates = new UrlTemplate[groupCount];
                    var bytes = new byte[Check(PrepareUrls(&master, address, groupRefs, groupCount, null, null, 0), "measure source URLs")];
                    fixed (UrlTemplate* entries = templates)
                    fixed (byte* shared = bytes)
                        Check(PrepareUrls(&master, address, groupRefs, groupCount, entries, shared, bytes.Length), "prepare source URLs");

                    var tracks = ProjectTracks(&master, groups.AsSpan(0, groupCount), sources, refs);
                    return new Catalog(tracks, input, effective, refs, sources, templates, bytes, variables, true);
                }
            }
            finally
            {
                ArrayPool<SourceScratch>.Shared.Return(scratch);
            }
        }
    }

    private static HlsTrack[] ProjectTracks(Master* master, ReadOnlySpan<SourceGroup> groups,
        ReadOnlySpan<SourceRef> sources, ReadOnlySpan<TrackRef> refs)
    {
        var tracks = new HlsTrack[groups.Length];
        var byGroup = new Dictionary<(HlsTrackKind Kind, string Name), List<int>>();
        for (int id = 0; id < groups.Length; id++)
        {
            var i = groups[id].FirstSource;
            Track physical;
            Event attributes;
            Check(ReadTrack(master, i, &attributes, &physical), "read track");
            var values = ReadAttributeList(master, attributes);
            var kind = physical.Kind == InBand ? RenditionKind(values.GetValueOrDefault("TYPE")) :
                physical.Kind == IFrameStream ? HlsTrackKind.IFrame : HlsTrackKind.Variant;

            var embedded = physical.Kind == InBand && physical.Uri.Length == 0;
            tracks[id] = new HlsTrack(id, kind, values.GetValueOrDefault("NAME"), values.GetValueOrDefault("LANGUAGE"),
                values.GetValueOrDefault("GROUP-ID"), values.GetValueOrDefault("CODECS"), physical.Width,
                physical.Height, physical.Bandwidth, embedded, i, groups[id].Count,
                [], new ReadOnlyDictionary<string, string>(values));
        }

        for (int i = 0; i < refs.Length; i++)
        {
            var id = sources[i].Group;
            var track = tracks[id];
            if (track.Kind is HlsTrackKind.Variant or HlsTrackKind.IFrame)
                continue;
            if (groups[id].FirstSource == i)
            {
                RegisterRendition(byGroup, track.Kind, track.GroupId, id);
                continue;
            }

            Track alternative;
            Event tag;
            Check(ReadTrack(master, i, &tag, &alternative), "read alternate rendition group");
            // Field one is MPD_HLS_RENDITION_GROUP_ID. The projection uses byte offsets from the event value.
            var start = alternative.Fields[2];
            var length = alternative.Fields[3];
            var name = length > 0 ? Encoding.UTF8.GetString(master->Document.Playlist.Source + tag.ValueStart + start, length) : null;
            RegisterRendition(byGroup, track.Kind, name, id);
        }

        for (int i = 0; i < tracks.Length; i++)
        {
            var track = tracks[i];
            if (track.Kind is not (HlsTrackKind.Variant or HlsTrackKind.IFrame))
                continue;
            var result = new List<int>();
            AppendGroup("AUDIO", HlsTrackKind.Audio);
            AppendGroup("VIDEO", HlsTrackKind.Video);
            AppendGroup("SUBTITLES", HlsTrackKind.Subtitles);
            AppendGroup("CLOSED-CAPTIONS", HlsTrackKind.ClosedCaptions);
            tracks[i] = track with { RelatedTrackIds = result.AsReadOnly() };

            void AppendGroup(string attribute, HlsTrackKind kind)
            {
                if (track.Attributes.TryGetValue(attribute, out var name) && byGroup.TryGetValue((kind, name), out var members))
                    result.AddRange(members);
            }
        }

        return tracks;
    }

    private static void RegisterRendition(Dictionary<(HlsTrackKind Kind, string Name), List<int>> groups,
        HlsTrackKind kind, string? name, int id)
    {
        if (name is null)
            return;
        var label = (kind, name);
        if (!groups.TryGetValue(label, out var members))
            groups.Add(label, members = []);
        if (!members.Contains(id))
            members.Add(id);
    }

    private static HlsTrackKind RenditionKind(string? name) => name switch
    {
        "AUDIO" => HlsTrackKind.Audio,
        "VIDEO" => HlsTrackKind.Video,
        "SUBTITLES" => HlsTrackKind.Subtitles,
        "CLOSED-CAPTIONS" => HlsTrackKind.ClosedCaptions,
        _ => HlsTrackKind.Unknown
    };

    private static Dictionary<string, string> ReadAttributeList(Master* master, Event tag)
    {
        var text = master->Document.Playlist.Source + tag.ValueStart;
        Attribute* scratch = stackalloc Attribute[20];
        var count = ReadAttributes(text, tag.ValueLength, scratch, 20);
        if (count != Capacity)
            return ProjectAttributes(text, scratch, Check(count, "read track attributes"));

        var fields = ArrayPool<Attribute>.Shared.Rent(tag.ValueLength / 3 + 1);
        try
        {
            fixed (Attribute* larger = fields)
                return ProjectAttributes(text, larger, Check(ReadAttributes(text, tag.ValueLength, larger, fields.Length),
                    "read track attributes"));
        }
        finally
        {
            ArrayPool<Attribute>.Shared.Return(fields);
        }
    }

    private static Dictionary<string, string> ProjectAttributes(byte* text, Attribute* fields, int count)
    {
        var result = new Dictionary<string, string>(count, StringComparer.Ordinal);
        for (int i = 0; i < count; i++)
        {
            var field = fields[i];
            result.TryAdd(Encoding.UTF8.GetString(text + field.KeyStart, field.KeyLength),
                Encoding.UTF8.GetString(text + field.ValueStart, field.ValueLength));
        }
        return result;
    }

    private static bool IsMaster(byte[] input)
    {
        fixed (byte* text = input)
        {
            var type = Classify(text, input.Length, HeaderAndMaster);
            if ((type & 1) == 0)
                throw new InvalidDataException("Expected an HLS playlist.");
            return (type & 2) != 0;
        }
    }

    internal readonly record struct VariableValues(byte[] Bytes, VariableRef[] Items)
    {
        internal static VariableValues Empty => new([], []);
    }
    internal readonly record struct VariableRef(int NameStart, int NameLength, int ValueStart, int ValueLength);

    private static (byte[] Input, VariableValues Variables) Expand(byte[] input, byte[] effective,
        VariableValues imports, int maxBytes, bool collectVariables)
    {
        if (input.AsSpan().IndexOf("#EXT-X-DEFINE:"u8) < 0 && input.AsSpan().IndexOf("{$"u8) < 0)
            return (input, VariableValues.Empty);

        var imported = new Variable[imports.Items.Length];
        fixed (byte* text = input, baseUrl = effective, importBytes = imports.Bytes)
        fixed (Variable* importRows = imported)
        {
            for (int i = 0; i < imported.Length; i++)
            {
                var item = imports.Items[i];
                imported[i] = new Variable { Name = importBytes + item.NameStart, NameLength = item.NameLength,
                    Value = importBytes + item.ValueStart, ValueLength = item.ValueLength };
            }

            var options = new VariableOptions { Url = baseUrl, UrlLength = effective.Length, Master = importRows,
                MasterCount = imported.Length, MaxExpandedBytes = maxBytes };
            ExpansionRequirements requirements;
            var status = MeasureExpansion(text, input.Length, &options, null, 0, &requirements);
            var variables = new Variable[requirements.Variables];
            fixed (Variable* variableRows = variables)
            {
                if (status == Capacity)
                    status = MeasureExpansion(text, input.Length, &options, variableRows, variables.Length, &requirements);
                Check(status, "measure variables");
                var lines = new Slice[requirements.Lines];
                var tokens = new Token[requirements.Tokens];
                var edits = new Edit[requirements.Edits];
                var query = new byte[requirements.QueryBytes];
                var expanded = new byte[requirements.ExpandedBytes];
                fixed (Slice* lineRows = lines)
                fixed (Token* tokenRows = tokens)
                fixed (Edit* editRows = edits)
                fixed (byte* queryBytes = query, output = expanded)
                {
                    var workspace = new ExpansionWorkspace
                    {
                        Lines = lineRows, LineCount = lines.Length, Tokens = tokenRows, TokenCount = tokens.Length,
                        Edits = editRows, EditCount = edits.Length, Variables = variableRows, VariableCount = variables.Length,
                        Query = queryBytes, QueryBytes = query.Length, Expanded = output, ExpandedBytes = expanded.Length
                    };
                    Expansion result;
                    Check(ExpandVariables(text, input.Length, &options, &workspace, &result), "expand variables");
                    return (result.Source == text ? input : expanded,
                        collectVariables ? CopyVariables(variableRows, result.VariableCount) : VariableValues.Empty);
                }
            }
        }
    }

    private static VariableValues CopyVariables(Variable* variables, int count)
    {
        if (count == 0)
            return VariableValues.Empty;
        var refs = new VariableRef[count];
        int bytes = 0;
        for (int i = 0; i < count; i++)
            bytes = checked(bytes + variables[i].NameLength + variables[i].ValueLength);
        var storage = new byte[bytes];
        int offset = 0;
        for (int i = 0; i < count; i++)
        {
            var variable = variables[i];
            var valueOffset = offset + variable.NameLength;
            refs[i] = new VariableRef(offset, variable.NameLength, valueOffset, variable.ValueLength);
            new ReadOnlySpan<byte>(variable.Name, variable.NameLength).CopyTo(storage.AsSpan(offset));
            new ReadOnlySpan<byte>(variable.Value, variable.ValueLength).CopyTo(storage.AsSpan(valueOffset));
            offset = valueOffset + variable.ValueLength;
        }
        return new VariableValues(storage, refs);
    }

    internal static HlsMediaPlaylist ReadMedia(HlsManifestResponse manifest, VariableValues variables, int maxBytes)
    {
        if (IsMaster(manifest.Utf8))
            throw new InvalidDataException("Expected an HLS media playlist.");
        var effective = Encoding.UTF8.GetBytes(manifest.EffectiveUrl);
        var (input, _) = Expand(manifest.Utf8, effective, variables, maxBytes, collectVariables: false);
        fixed (byte* text = input, baseUrl = effective)
        {
            MediaStorage size;
            Check(MeasureMedia(text, input.Length, baseUrl, effective.Length, &size), "measure media playlist");
            var maps = new Map[size.Rows.Maps];
            var keys = new Key[size.Rows.Keys];
            var declarations = new Declaration[size.Rows.Declarations];
            var bytes = new byte[size.Bytes];
            var segmentUrls = new Slice[size.SegmentUrls];
            var partUrls = new Slice[size.PartUrls];
            var segmentRuns = new Run[size.SegmentRuns];
            var partRuns = new Run[size.PartRuns];
            fixed (Map* mapRows = maps)
            fixed (Key* keyRows = keys)
            fixed (Declaration* declarationRows = declarations)
            fixed (byte* storage = bytes)
            fixed (Slice* segments = segmentUrls, parts = partUrls)
            fixed (Run* segmentPlan = segmentRuns, partPlan = partRuns)
            {
                var workspace = new MediaWorkspace
                {
                    Media = new LiveWorkspace
                    {
                        Maps = mapRows, MapCapacity = maps.Length, Keys = keyRows, KeyCapacity = keys.Length,
                        Declarations = declarationRows, DeclarationCapacity = declarations.Length,
                        Bytes = storage, ByteCapacity = bytes.Length
                    },
                    Segments = new RowBuffer { Urls = segments, Runs = segmentPlan, Count = size.Rows.Segments,
                        UrlCapacity = segmentUrls.Length, RunCapacity = segmentRuns.Length },
                    Parts = new RowBuffer { Urls = parts, Runs = partPlan, Count = size.Rows.Parts,
                        UrlCapacity = partUrls.Length, RunCapacity = partRuns.Length },
                    Storage = &size
                };
                Snapshot result;
                Check(ParseMedia(text, input.Length, baseUrl, effective.Length, null, &workspace, &result), "read media playlist");
                return ProjectMedia(manifest.EffectiveUrl, &result);
            }
        }
    }

    private static HlsMediaPlaylist ProjectMedia(string url, Snapshot* snapshot)
    {
        var media = snapshot->Media;
        var maps = new HlsInitialization[media.MapCount];
        for (int i = 0; i < maps.Length; i++)
        {
            var map = media.Maps[i];
            maps[i] = new HlsInitialization(Decode(map.Url) ?? "", AsRange(map.Range, map.Flags), map.Key);
        }

        var keys = new HlsKey[media.KeyCount];
        for (int i = 0; i < keys.Length; i++)
        {
            var key = media.Keys[i];
            keys[i] = new HlsKey(Decode(key.Method), Decode(key.Uri), Decode(key.Format), Decode(key.Versions),
                Decode(key.Id), Decode(key.RawIv), Decode(key.InlinePayload));
        }

        var tags = new HlsPlaylistDeclaration[media.DeclarationCount];
        for (int i = 0; i < tags.Length; i++)
        {
            var tag = media.Declarations[i];
            tags[i] = new HlsPlaylistDeclaration(tag.Kind, Decode(tag.Attributes), Decode(tag.Id), Decode(tag.Url),
                tag.LastSequence, tag.LastPart);
        }

        var buffer = ArrayPool<byte>.Shared.Rent(1024);
        try
        {
            var segments = ProjectRows(snapshot, 0, media.SegmentCount, [], ref buffer);
            var parts = ProjectRows(snapshot, 1, media.PartCount, segments, ref buffer);
            return new HlsMediaPlaylist(url, Decode(media.PlaylistType), media.TargetDuration, media.PartTarget,
                media.MediaSequence, media.Duration, (media.Flags & 1) != 0, Array.AsReadOnly(segments),
                Array.AsReadOnly(parts), Array.AsReadOnly(maps), Array.AsReadOnly(keys), Array.AsReadOnly(tags),
                media.DiscontinuitySequence, media.SkippedSegments, Decode(media.RemovedDateRanges), media.HoldBack,
                media.PartHoldBack, media.CanSkipUntil, media.Flags);
        }
        finally
        {
            ArrayPool<byte>.Shared.Return(buffer);
        }
    }

    private static HlsSegment[] ProjectRows(Snapshot* snapshot, byte part, int count, HlsSegment[] complete, ref byte[] buffer)
    {
        var result = new HlsSegment[count];
        double start = 0;
        long previousSequence = long.MinValue;
        int parent = 0;
        for (int i = 0; i < count; i++)
        {
            Segment row;
            int length;
            fixed (byte* output = buffer)
                length = WriteRow(snapshot, part, i, &row, output, buffer.Length);
            if (length == Capacity)
            {
                var needed = Check(WriteRow(snapshot, part, i, null, null, 0), "measure segment URL");
                var replacement = ArrayPool<byte>.Shared.Rent(needed);
                ArrayPool<byte>.Shared.Return(buffer);
                buffer = replacement;
                fixed (byte* output = buffer)
                    length = WriteRow(snapshot, part, i, &row, output, buffer.Length);
            }

            Check(length, "read segment");
            if (part != 0 && row.Sequence != previousSequence)
            {
                while (parent < complete.Length && complete[parent].Sequence < row.Sequence)
                    parent++;
                start = parent < complete.Length ? complete[parent].StartSeconds : snapshot->Media.Duration;
                previousSequence = row.Sequence;
            }
            result[i] = new HlsSegment(Encoding.UTF8.GetString(buffer, 0, length),
                start, row.Duration, row.Sequence, row.Discontinuity, row.Part, row.ProgramDateTime >= 0 ? row.ProgramDateTime : null,
                AsRange(row.Range, row.Flags), (row.Flags & 16) != 0, (row.Flags & 8) != 0, (row.Flags & 32) != 0,
                row.Map, row.Key);
            if (row.Duration > 0)
                start += row.Duration;
        }
        return result;
    }

    private static HlsByteRange? AsRange(Range range, uint flags) =>
        (flags & RangeValid) != 0 ? new HlsByteRange(range.Start, range.End) : null;

    private static string? Decode(Text text) =>
        text.Length > 0 ? Encoding.UTF8.GetString(text.Bytes, text.Length) : null;

    private static int Check(int status, string action) =>
        status >= 0 ? status : throw new InvalidDataException($"Native HLS parser could not {action} ({status}).");
}
