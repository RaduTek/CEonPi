// hdmicap.cs - records the stream of an AVerMedia Live Gamer Portable Lite
// (GL310, "AVerMedia C835"). Used by capture.py, which compiles it with the C#
// compiler of the .NET Framework (C# 5) and describes the card's traps in
// docs/automation.md.
//
// Usage: hdmicap <part of the device names> <folder> [hdmi | line]
//
// The card compresses the picture itself. The graph is
//   crossbar -> capture -> encoder -> sample grabber -> null renderer
// and the encoder gives an MPEG transport stream (H.264, AAC). Every start of
// the graph writes a new file seg000.ts, seg001.ts, ... in the folder.
//
// The graph is built again when the HDMI signal comes back, when no data comes
// although there is a signal, and on "restart" on stdin. "stop" or the end of
// stdin ends the program. The last argument selects the sound: HDMI (default) or
// the analog line input. Only a new graph follows a changed resolution: after
// just Stop and Run the card keeps the old one, or gives no data. Events on stdout: ready, signal 0|1, segment <file>,
// restart <reason>, error <text>.

using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
using System.Threading;

[ComImport, Guid("29840822-5B84-11D0-BD3B-00A0C911CE86"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface ICreateDevEnum
{
    [PreserveSig] int CreateClassEnumerator([In] ref Guid type, out IEnumMoniker moniker, int flags);
}

[ComImport, Guid("55272A00-42CB-11CE-8135-00AA004BB851"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IPropertyBag
{
    [PreserveSig] int Read([MarshalAs(UnmanagedType.LPWStr)] string name, ref object value, IntPtr log);
}

[ComImport, Guid("56A86891-0AD4-11CE-B03A-0020AF0BA770"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IPin
{
    [PreserveSig] int Connect(IPin pin, IntPtr type);
    [PreserveSig] int ReceiveConnection(IPin pin, IntPtr type);
    [PreserveSig] int Disconnect();
    [PreserveSig] int ConnectedTo(out IPin pin);
    [PreserveSig] int ConnectionMediaType(IntPtr type);
    [PreserveSig] int QueryPinInfo(IntPtr info);
    [PreserveSig] int QueryDirection(out int direction);    // 0 input, 1 output
}

[ComImport, Guid("56A86892-0AD4-11CE-B03A-0020AF0BA770"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IEnumPins
{
    [PreserveSig] int Next(int count, out IPin pin, IntPtr fetched);
}

[ComImport, Guid("56A86895-0AD4-11CE-B03A-0020AF0BA770"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IBaseFilter
{
    [PreserveSig] int GetClassID(out Guid id);
    [PreserveSig] int Stop();
    [PreserveSig] int Pause();
    [PreserveSig] int Run(long start);
    [PreserveSig] int GetState(int timeout, out int state);
    [PreserveSig] int SetSyncSource(IntPtr clock);
    [PreserveSig] int GetSyncSource(out IntPtr clock);
    [PreserveSig] int EnumPins(out IEnumPins pins);
}

[ComImport, Guid("56A8689F-0AD4-11CE-B03A-0020AF0BA770"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IFilterGraph
{
    [PreserveSig] int AddFilter(IBaseFilter filter, [MarshalAs(UnmanagedType.LPWStr)] string name);
    [PreserveSig] int RemoveFilter(IBaseFilter filter);
    [PreserveSig] int EnumFilters(out IntPtr filters);
    [PreserveSig] int FindFilterByName([MarshalAs(UnmanagedType.LPWStr)] string name, out IBaseFilter filter);
    [PreserveSig] int ConnectDirect(IPin output, IPin input, IntPtr type);
}

[ComImport, Guid("56A86899-0AD4-11CE-B03A-0020AF0BA770"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IMediaFilter
{
    [PreserveSig] int GetClassID(out Guid id);
    [PreserveSig] int Stop();
    [PreserveSig] int Pause();
    [PreserveSig] int Run(long start);
    [PreserveSig] int GetState(int timeout, out int state);
    [PreserveSig] int SetSyncSource(IntPtr clock);
}

[ComImport, Guid("56A868B1-0AD4-11CE-B03A-0020AF0BA770"), InterfaceType(ComInterfaceType.InterfaceIsDual)]
interface IMediaControl
{
    [PreserveSig] int Run();
    [PreserveSig] int Pause();
    [PreserveSig] int Stop();
}

[ComImport, Guid("C6E13350-30AC-11D0-A18C-00A0C9118956"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAMAnalogVideoDecoder
{
    [PreserveSig] int get_AvailableTVFormats(out int formats);
    [PreserveSig] int put_TVFormat(int format);
    [PreserveSig] int get_TVFormat(out int format);
    [PreserveSig] int get_HorizontalLocked(out int locked);
}

[ComImport, Guid("C6E13380-30AC-11D0-A18C-00A0C9118956"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface IAMCrossbar
{
    [PreserveSig] int get_PinCounts(out int outputs, out int inputs);
    [PreserveSig] int CanRoute(int output, int input);
    [PreserveSig] int Route(int output, int input);
    [PreserveSig] int get_IsRoutedTo(int output, out int input);
    [PreserveSig] int get_CrossbarPinInfo([MarshalAs(UnmanagedType.Bool)] bool isInput, int index,
                                          out int related, out int type);
}

[StructLayout(LayoutKind.Sequential)]
class MediaType
{
    public Guid major, sub;
    public int fixedSize, temporal, sampleSize;
    public Guid format;
    public IntPtr unknown;
    public int formatSize;
    public IntPtr formatData;
}

[ComImport, Guid("0579154A-2B53-4994-B0D0-E773148EFF85"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface ISampleGrabberCB
{
    [PreserveSig] int SampleCB(double time, IntPtr sample);
    [PreserveSig] int BufferCB(double time, IntPtr buffer, int length);
}

[ComImport, Guid("6B652FFF-11FE-4FCE-92AD-0266B5D7C78F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
interface ISampleGrabber
{
    [PreserveSig] int SetOneShot(int oneShot);
    [PreserveSig] int SetMediaType([In] MediaType type);
    [PreserveSig] int GetConnectedMediaType([Out] MediaType type);
    [PreserveSig] int SetBufferSamples(int buffer);
    [PreserveSig] int GetCurrentBuffer(ref int size, IntPtr buffer);
    [PreserveSig] int GetCurrentSample(out IntPtr sample);
    [PreserveSig] int SetCallback(ISampleGrabberCB callback, int which);    // 1 = BufferCB
}

class Failure : Exception
{
    public Failure(string text) : base(text) { }
}

class HdmiCap : ISampleGrabberCB
{
    static readonly Guid CrossbarCategory = new Guid("A799A801-A46D-11D0-A18C-00A02401DCD4");
    static readonly Guid CaptureCategory = new Guid("860BB310-5D01-11D0-BD3B-00A0C911CE86");
    static readonly Guid EncoderCategory = new Guid("19689BF6-C384-48FD-AD51-90E58C79F70B");
    static readonly Guid BaseFilterId = typeof(IBaseFilter).GUID;

    const int StallMs = 2000;       // no data for this long: restart
    const int SettleMs = 300;       // from the signal's return to the restart
    const int RateMs = 500;         // a start this long takes over the sample rate
    const int HangMs = 10000;       // a driver call that takes this long never returns

    // PhysicalConnectorType: the card's HDMI sound calls itself S/PDIF
    const int LineIn = 0x1001, Spdif = 0x1004, AudioDecoder = 0x1009;

    readonly string folder, name;
    int sound;                      // connector type
    // The first start after a change of the sound input still has the old
    // input's sample rate in the stream (line in is 48 kHz): its data is dropped
    volatile bool rateIsOld;
    volatile int oldRateSince;      // 0 = no data yet
    readonly System.Collections.Generic.List<object> objects =
        new System.Collections.Generic.List<object>();     // of the graph
    readonly object fileLock = new object();
    FileStream file;
    int segment;
    byte[] block = new byte[65536];
    volatile int lastData;          // Environment.TickCount
    volatile bool restartAsked, stopAsked;
    volatile int busySince;         // 0 = not in a driver call

    IMediaControl control;
    IAMAnalogVideoDecoder decoder;
    bool running;

    HdmiCap(string name, string folder, int sound)
    {
        this.sound = sound;
        this.name = name;
        this.folder = folder;
    }

    static void Say(string text)
    {
        lock (Console.Out)
        {
            Console.WriteLine(text);
            Console.Out.Flush();
        }
    }

    static object Create(string clsid)
    {
        return Activator.CreateInstance(Type.GetTypeFromCLSID(new Guid(clsid), true));
    }

    // The first device of the category with this text in its name. No other
    // device is opened.
    static IBaseFilter Find(Guid category, string name, string what)
    {
        ICreateDevEnum devices = (ICreateDevEnum)Create("62BE5D10-60EB-11D0-BD3B-00A0C911CE86");
        IEnumMoniker monikers;
        if (devices.CreateClassEnumerator(ref category, out monikers, 0) == 0)
        {
            IMoniker[] one = new IMoniker[1];
            while (monikers.Next(1, one, IntPtr.Zero) == 0)
            {
                Guid id = typeof(IPropertyBag).GUID;
                object bag, value = null, filter;
                one[0].BindToStorage(null, null, ref id, out bag);
                ((IPropertyBag)bag).Read("FriendlyName", ref value, IntPtr.Zero);
                if (((value as string) ?? "").IndexOf(name, StringComparison.OrdinalIgnoreCase) < 0)
                    continue;
                id = BaseFilterId;
                one[0].BindToObject(null, null, ref id, out filter);
                return (IBaseFilter)filter;
            }
        }
        throw new Failure("no " + what + " named '" + name + "' (card not connected?)");
    }

    // Connects free pins of the two filters; returns how many it could.
    static int Join(IFilterGraph graph, IBaseFilter from, IBaseFilter to)
    {
        int count = 0, direction;
        IEnumPins outputs, inputs;
        IPin output, input, other;
        from.EnumPins(out outputs);
        while (outputs.Next(1, out output, IntPtr.Zero) == 0)
        {
            output.QueryDirection(out direction);
            if (direction != 1)
                continue;
            to.EnumPins(out inputs);
            while (inputs.Next(1, out input, IntPtr.Zero) == 0)
            {
                input.QueryDirection(out direction);
                if (direction != 0 || input.ConnectedTo(out other) == 0)
                    continue;
                if (graph.ConnectDirect(output, input, IntPtr.Zero) >= 0)
                {
                    count++;
                    break;
                }
            }
        }
        return count;
    }

    // Connects the sound output to the first input of the type. The card has two
    // line inputs; the first is the socket (the second only gives noise).
    // Returns false if it was connected already.
    static bool RouteSound(IAMCrossbar crossbar, int wanted)
    {
        int outputs, inputs, related, type, now;
        crossbar.get_PinCounts(out outputs, out inputs);
        for (int o = 0; o < outputs; o++)
        {
            crossbar.get_CrossbarPinInfo(false, o, out related, out type);
            if (type != AudioDecoder)
                continue;
            crossbar.get_IsRoutedTo(o, out now);
            for (int i = 0; i < inputs; i++)
            {
                crossbar.get_CrossbarPinInfo(true, i, out related, out type);
                if (type == wanted && crossbar.CanRoute(o, i) == 0 && crossbar.Route(o, i) >= 0)
                    return i != now;
            }
        }
        throw new Failure("cannot select the sound input");
    }

    T Keep<T>(T filter)
    {
        objects.Add(filter);
        return filter;
    }

    void Build()
    {
        busySince = Environment.TickCount | 1;
        IFilterGraph graph = Keep((IFilterGraph)Create("E436EBB3-524F-11CE-9F53-0020AF0BA770"));
        IBaseFilter crossbar = Keep(Find(CrossbarCategory, name, "crossbar"));
        IBaseFilter capture = Keep(Find(CaptureCategory, name, "capture device"));
        IBaseFilter encoder = Keep(Find(EncoderCategory, name, "encoder"));
        IBaseFilter grabber = Keep((IBaseFilter)Create("C1F400A0-3F08-11D3-9F0B-006008039E37"));
        IBaseFilter sink = Keep((IBaseFilter)Create("C1F400A4-3F08-11D3-9F0B-006008039E37"));

        MediaType stream = new MediaType();
        stream.major = new Guid("E436EB83-524F-11CE-9F53-0020AF0BA770");
        ISampleGrabber grab = (ISampleGrabber)grabber;
        grab.SetMediaType(stream);
        grab.SetBufferSamples(0);
        grab.SetCallback(this, 1);

        graph.AddFilter(crossbar, "crossbar");
        graph.AddFilter(capture, "capture");
        graph.AddFilter(encoder, "encoder");
        graph.AddFilter(grabber, "grabber");
        graph.AddFilter(sink, "sink");
        // Video and audio: without the audio path the capture filter does not
        // start (0x8007048F)
        if (Join(graph, crossbar, capture) != 2)
            throw new Failure("cannot connect the crossbar (is another program using the card?)");
        if (Join(graph, capture, encoder) < 1 || Join(graph, encoder, grabber) != 1 ||
            Join(graph, grabber, sink) != 1)
            throw new Failure("cannot connect the encoder (is another program using the card?)");
        // Always: the card keeps the input that the last program selected
        if (RouteSound((IAMCrossbar)crossbar, sound))
            rateIsOld = true;
        ((IMediaFilter)graph).SetSyncSource(IntPtr.Zero);
        control = (IMediaControl)graph;
        decoder = (IAMAnalogVideoDecoder)capture;
        busySince = 0;
    }

    // Lets go of the card. Without the collections the pins would keep the
    // filters alive.
    void Release()
    {
        busySince = Environment.TickCount | 1;
        control = null;
        decoder = null;
        foreach (object one in objects)
            Marshal.FinalReleaseComObject(one);
        objects.Clear();
        GC.Collect();
        GC.WaitForPendingFinalizers();
        GC.Collect();
        busySince = 0;
    }

    public int SampleCB(double time, IntPtr sample) { return 0; }

    public int BufferCB(double time, IntPtr buffer, int length)
    {
        lastData = Environment.TickCount;
        if (rateIsOld)
        {
            if (oldRateSince == 0)
                oldRateSince = lastData | 1;
            return 0;
        }
        lock (fileLock)
        {
            if (file == null)
            {
                string name = string.Format("seg{0:000}.ts", segment++);
                file = new FileStream(Path.Combine(folder, name), FileMode.Create, FileAccess.Write,
                                      FileShare.Read | FileShare.Delete);
                Say("segment " + name);
            }
            if (block.Length < length)
                block = new byte[length];
            Marshal.Copy(buffer, block, 0, length);
            file.Write(block, 0, length);
            file.Flush();           // capture.py reads the end of it
        }
        return 0;
    }

    void Stop()
    {
        if (running)
        {
            busySince = Environment.TickCount | 1;
            control.Stop();
            busySince = 0;
            running = false;
        }
        lock (fileLock)
        {
            if (file != null)
                file.Close();
            file = null;
        }
    }

    void Start()
    {
        busySince = Environment.TickCount | 1;
        int hr = control.Run();
        busySince = 0;
        running = true;             // also after an error: some filters may run
        lastData = Environment.TickCount;
        if (hr < 0)
            Say(string.Format("error the capture does not start (0x{0:X8})", hr));
    }

    void ReadCommands()
    {
        string line;
        while ((line = Console.In.ReadLine()) != null && line != "stop")
        {
            if (line == "restart")
                restartAsked = true;
        }
        stopAsked = true;
    }

    void Watchdog()
    {
        for (;;)
        {
            Thread.Sleep(500);
            int since = busySince;
            if (since != 0 && unchecked(Environment.TickCount - since) > HangMs)
            {
                Say("error the driver hangs");
                System.Diagnostics.Process.GetCurrentProcess().Kill();
            }
        }
    }

    void Loop()
    {
        int locked = -1, now, value;
        int due = 0;                // when to restart after the signal's return
        bool pending = false;

        while (!stopAsked)
        {
            now = Environment.TickCount;
            if (decoder.get_HorizontalLocked(out value) < 0)
                value = 0;
            if (value != locked)
            {
                locked = value;
                Say("signal " + (locked != 0 ? "1" : "0"));
                pending = locked != 0;
                due = unchecked(now + (running ? SettleMs : 0));
            }

            string reason = null;
            if (restartAsked)
                reason = "asked";
            else if (pending && unchecked(now - due) >= 0)
                reason = "signal";
            else if (locked != 0 && !pending && unchecked(now - lastData) > StallMs)
                reason = "no data";
            else if (oldRateSince != 0 && unchecked(now - oldRateSince) > RateMs)
            {
                reason = "sound input";
                rateIsOld = false;
                oldRateSince = 0;
            }
            if (reason != null && locked != 0)
            {
                pending = false;
                restartAsked = false;
                if (running)
                    Say("restart " + reason);
                Stop();
                Release();
                Build();
                Start();
            }
            Thread.Sleep(50);
        }
        Stop();
        if (sound != Spdif)
            BackToHdmi(locked != 0);
    }

    // The card keeps the input after the program ends, and on the line input it
    // passes no HDMI sound on to its outputs. One start with the data dropped,
    // so that the next recording does not get the line input's sample rate.
    void BackToHdmi(bool signal)
    {
        sound = Spdif;
        oldRateSince = 0;
        Release();
        Build();
        if (signal)
        {
            rateIsOld = true;
            Start();
            Thread.Sleep(RateMs);
            Stop();
        }
        Say("sound input hdmi");
    }

    [MTAThread]
    static int Main(string[] args)
    {
        string sound = args.Length == 3 ? args[2] : "hdmi";
        if (args.Length < 2 || args.Length > 3 || (sound != "hdmi" && sound != "line"))
        {
            Say("error usage: hdmicap <device name> <folder> [hdmi | line]");
            return 2;
        }
        try
        {
            HdmiCap cap = new HdmiCap(args[0], args[1], sound == "line" ? LineIn : Spdif);
            Thread watchdog = new Thread(cap.Watchdog);
            watchdog.IsBackground = true;
            watchdog.Start();
            cap.Build();
            Thread commands = new Thread(cap.ReadCommands);
            commands.IsBackground = true;
            commands.Start();
            Say("ready");
            cap.Loop();
            return 0;
        }
        catch (Exception e)
        {
            Say("error " + e.Message.Replace("\r", " ").Replace("\n", " "));
            return 1;
        }
    }
}
