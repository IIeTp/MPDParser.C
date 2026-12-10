using System.Runtime.InteropServices;

namespace MPDParser.C;

internal static unsafe partial class HlsNative
{
    private const string Library = "mpdparser_c";

    internal struct Slice { public int Start, Length; }
    private struct Text
    {
        public byte* Bytes;
        public int Length;

        public Text(byte* bytes, int length) { Bytes = bytes; Length = length; }
    }

    private struct Document { public byte* Source; public int SourceLength, Events, Tracks; }
    private struct Resolved { public Document Playlist; public int Urls, UrlBytes; }
    private struct Master { public Resolved Document; public TrackRef* Tracks; public Text Prefix; }
    internal struct TrackRef { public int Event; public Slice Uri; public int AttributeLineStart; }
    internal struct SourceGroup { public int FirstSource, Count; }
    internal struct SourceRef { public int Group, Next, UrlIndex; }
    internal struct UrlTemplate { public Slice Url, Omit; }

    [StructLayout(LayoutKind.Sequential, Size = 64)]
    private struct SourceScratch { private ulong alignment; }

    private struct Event { public int Kind, LineStart, LineLength, ValueStart, ValueLength; }
    private struct Attribute { public int KeyStart, KeyLength, ValueStart, ValueLength; }
    private struct Track
    {
        public int Kind, Event;
        public Slice Uri;
        public double FrameRate;
        public int Bandwidth, AverageBandwidth, Width, Height, Flags, RenditionType;
        public fixed int Fields[20];
    }

    private struct Variable { public byte* Name; public int NameLength; public byte* Value; public int ValueLength; }
    private struct VariableOptions
    {
        public byte* Url;
        public int UrlLength;
        public Variable* Master;
        public int MasterCount;
        public long MaxExpandedBytes;
    }
    private struct Token { public int Kind, Start, Length, ValueLength; }
    private struct Edit { public byte* Value; public int Start, Length, ValueLength; }
    private struct ExpansionWorkspace
    {
        public Slice* Lines;
        public int LineCount;
        public Token* Tokens;
        public int TokenCount;
        public Edit* Edits;
        public int EditCount;
        public Variable* Variables;
        public int VariableCount;
        public byte* Query;
        public int QueryBytes;
        public byte* Expanded;
        public int ExpandedBytes;
    }
    private struct ExpansionRequirements { public int Lines, Tokens, Edits, Variables, QueryBytes, ExpandedBytes; }
    private struct Expansion { public byte* Source; public int Length, VariableCount; }

    private struct MediaCapacity { public int Segments, Parts, Maps, Keys, Declarations; }
    private struct DurationStorage { public int Bytes, Values, Period; }
    private struct MediaStorage
    {
        public MediaCapacity Rows;
        public int Bytes, SegmentUrls, PartUrls, History, SegmentRuns, PartRuns;
        public DurationStorage SegmentDurations, PartDurations;
    }
    private struct Range { public long Start, End; }
    private struct Map { public Text Url; public Range Range; public int Key; public uint Flags; }
    private struct Key
    {
        public Text Method, Uri, Format, Versions, Id, RawIv, InlinePayload;
        public fixed byte Iv[16];
        public int HasIv;
    }
    private struct Declaration
    {
        public Text Attributes, Id, Url;
        public long LastSequence, LastPart;
        public int Kind;
    }

    private struct LiveWorkspace
    {
        public Map* Maps;
        public int MapCapacity;
        public Key* Keys;
        public int KeyCapacity;
        public Declaration* Declarations;
        public int DeclarationCapacity;
        public byte* Bytes;
        public int ByteCapacity;
    }
    [StructLayout(LayoutKind.Sequential, Size = 80)]
    private struct Run { private ulong alignment; }
    private struct RowBuffer
    {
        public Slice* Urls;
        public Run* Runs;
        public int Count, UrlCapacity, RunCapacity;
    }
    private struct MediaWorkspace
    {
        public LiveWorkspace Media;
        public RowBuffer Segments, Parts;
        public void* History;
        public int HistoryCapacity;
        public VariableOptions* Variables;
        public ExpansionWorkspace* Expansion;
        public byte* Line;
        public int LineCapacity;
        public MediaStorage* Storage;
    }
    private struct LiveSnapshot
    {
        public int SegmentCount, PartCount;
        public Map* Maps;
        public int MapCount;
        public Key* Keys;
        public int KeyCount;
        public Declaration* Declarations;
        public int DeclarationCount;
        public Text PlaylistType, RemovedDateRanges;
        public long MediaSequence, SkippedSegments;
        public int DiscontinuitySequence, TargetDuration;
        public double Duration, PartTarget, HoldBack, PartHoldBack, CanSkipUntil;
        public uint Flags;
        public int BytesUsed;
    }
    private struct Rows
    {
        public Slice* Urls;
        public Run* Runs;
        public byte* Text;
        public Text Prefix;
        public Slice SharedUrl;
        public int Count, RunCount, TextLength, DurationOffset;
    }
    private struct Snapshot
    {
        public LiveSnapshot Media;
        public Rows Segments, Parts;
        public void* History;
        public int HistoryCount, HistorySegments, PartHistoryCount, HistoryParts;
    }
    private struct Segment
    {
        public Text Url;
        public double Duration;
        public long Sequence, ProgramDateTime;
        public Range Range;
        public int Discontinuity, Part, Map, Key;
        public uint Flags;
    }

    [LibraryImport(Library, EntryPoint = "mpd_classify_hls_playlist_utf8")]
    private static partial int Classify(byte* input, int length, int mode);

    [LibraryImport(Library, EntryPoint = "mpd_hls_read_streamed_master_utf8")]
    private static partial int ReadMaster(byte* input, int length, byte* url, int urlLength,
        TrackRef* tracks, int capacity, void* urls, Master* result);

    [LibraryImport(Library, EntryPoint = "mpd_hls_streamed_master_track")]
    private static partial int ReadTrack(Master* master, int ordinal, Event* attributes, Track* track);

    [LibraryImport(Library, EntryPoint = "mpd_parse_hls_attributes_utf8")]
    private static partial int ReadAttributes(byte* input, int length, Attribute* fields, int capacity);

    [LibraryImport(Library, EntryPoint = "mpd_hls_group_yandex_sources_utf8")]
    private static partial int Group(Master* master, void* urls, Text effectiveUrl, SourceGroup* groups,
        SourceRef* sources, SourceScratch* scratch, int capacity);

    [LibraryImport(Library, EntryPoint = "mpd_hls_prepare_source_urls_utf8")]
    private static partial int PrepareUrls(Master* master, Text effectiveUrl, SourceGroup* groups, int count,
        UrlTemplate* templates, byte* bytes, int capacity);

    [LibraryImport(Library, EntryPoint = "mpd_hls_write_source_url_utf8")]
    private static partial int WriteUrl(Master* master, Text effectiveUrl, int source, UrlTemplate* entry,
        Text shared, byte* output, int capacity);

    [LibraryImport(Library, EntryPoint = "mpd_hls_measure_expansion_utf8")]
    private static partial int MeasureExpansion(byte* input, int length, VariableOptions* options, Variable* scratch,
        int capacity, ExpansionRequirements* result);

    [LibraryImport(Library, EntryPoint = "mpd_hls_expand_with_context_utf8")]
    private static partial int ExpandVariables(byte* input, int length, VariableOptions* options,
        ExpansionWorkspace* workspace, Expansion* result);

    [LibraryImport(Library, EntryPoint = "mpd_hls_measure_media_storage_utf8")]
    private static partial int MeasureMedia(byte* input, int length, byte* url, int urlLength, MediaStorage* result);

    [LibraryImport(Library, EntryPoint = "mpd_hls_read_compact_media_utf8")]
    private static partial int ParseMedia(byte* input, int length, byte* url, int urlLength, Snapshot* previous,
        MediaWorkspace* workspace, Snapshot* result);

    [LibraryImport(Library, EntryPoint = "mpd_hls_write_compact_media_row_utf8")]
    private static partial int WriteRow(Snapshot* snapshot, byte part, int ordinal, Segment* row, byte* url, int capacity);
}
