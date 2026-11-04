// SafeExclusiveAudio.cs —— WASAPI 独占下稳定拿到 24-in-32
//
// 设计依据（见 docs\方案-WASAPI独占24in32.md）：
//   1) IsFormatSupported 对 24-in-32 说不行，但 Initialize 能成功 → 别问，直接开
//   2) Initialize 顺带改速率会蓝屏 → 先用 IPolicyConfig 空闲改速率，再开流
//   3) 失败要退避（1s→2s→4s），不能连打
//
// 编译：
//   csc /nologo /platform:x64 /target:exe /out:SafeExclusiveAudio.exe SafeExclusiveAudio.cs
// 用法：
//   SafeExclusiveAudio.exe --list
//   SafeExclusiveAudio.exe <端点ID或GUID前缀> <rate> [秒数]
//   SafeExclusiveAudio.exe <端点ID或GUID前缀> --auto [秒数]     // 按当前速率播

using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;

namespace SafeExclusive
{
    // ---------------- WASAPI 互操作 ----------------
    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct WAVEFORMATEX
    {
        public ushort wFormatTag; public ushort nChannels; public uint nSamplesPerSec;
        public uint nAvgBytesPerSec; public ushort nBlockAlign; public ushort wBitsPerSample; public ushort cbSize;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct WAVEFORMATEXTENSIBLE
    {
        public WAVEFORMATEX Format;
        public ushort wValidBitsPerSample;
        public uint dwChannelMask;
        public Guid SubFormat;
    }

    [ComImport, Guid("BCDE0395-E52F-467C-8E3D-C4579291692E")] public class MMDeviceEnumerator { }

    [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    public interface IMMDeviceEnumerator
    {
        [PreserveSig] int EnumAudioEndpoints(int flow, int mask, out IMMDeviceCollection c);
        [PreserveSig] int GetDefaultAudioEndpoint(int flow, int role, out IMMDevice d);
    }

    [ComImport, Guid("0BD7A1BE-7A1A-44DB-8397-CC5392387B5E"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    public interface IMMDeviceCollection
    {
        [PreserveSig] int GetCount(out int c);
        [PreserveSig] int Item(int i, out IMMDevice d);
    }

    [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    public interface IMMDevice
    {
        [PreserveSig] int Activate(ref Guid iid, uint ctx, IntPtr p, [MarshalAs(UnmanagedType.IUnknown)] out object o);
        [PreserveSig] int OpenPropertyStore(uint access, out IntPtr props);
        [PreserveSig] int GetId([MarshalAs(UnmanagedType.LPWStr)] out string id);
        [PreserveSig] int GetState(out uint s);
    }

    [ComImport, Guid("1CB9AD4C-DBFA-4C32-B178-C2F568A703B2"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    public interface IAudioClient
    {
        [PreserveSig] int Initialize(int shareMode, uint flags, long bufDuration, long periodicity, IntPtr format, IntPtr sessionGuid);
        [PreserveSig] int GetBufferSize(out uint frames);
        [PreserveSig] int GetStreamLatency(out long l);
        [PreserveSig] int GetCurrentPadding(out uint f);
        [PreserveSig] int IsFormatSupported(int shareMode, IntPtr format, out IntPtr closest);
        [PreserveSig] int GetMixFormat(out IntPtr f);
        [PreserveSig] int GetDevicePeriod(out long a, out long b);
        [PreserveSig] int Start();
        [PreserveSig] int Stop();
        [PreserveSig] int Reset();
        [PreserveSig] int SetEventHandle(IntPtr h);
        [PreserveSig] int GetService(ref Guid iid, [MarshalAs(UnmanagedType.IUnknown)] out object svc);
    }

    [ComImport, Guid("F294ACFC-3146-4483-A7BF-ADDCA7C260E2"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    public interface IAudioRenderClient
    {
        [PreserveSig] int GetBuffer(uint frames, out IntPtr data);
        [PreserveSig] int ReleaseBuffer(uint written, uint flags);
    }

    [ComImport, Guid("CD63314F-3FBA-4A1B-812C-EF96358728E7"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    public interface IAudioClock
    {
        [PreserveSig] int GetFrequency(out long freq);
        [PreserveSig] int GetPosition(out long pos, out long qpc);
    }

    // ---------------- IPolicyConfig（改设备默认格式/速率） ----------------
    [ComImport, Guid("870AF99C-171D-4F9E-AF0D-E63DF40C2BC9")] public class CPolicyConfigClient { }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct PROPERTYKEY { public Guid fmtid; public int pid; }

    [StructLayout(LayoutKind.Explicit)]
    public struct PROPVARIANT
    {
        [FieldOffset(0)] public ushort vt;
        [FieldOffset(8)] public IntPtr pointer;
    }

    [ComImport, Guid("f8679f50-850a-41cf-9c72-430f290290c8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    public interface IPolicyConfig
    {
        [PreserveSig] int GetMixFormat([MarshalAs(UnmanagedType.LPWStr)] string id, out IntPtr fmt);
        [PreserveSig] int GetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id, int def, out IntPtr fmt);
        [PreserveSig] int ResetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id);
        [PreserveSig] int SetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string id, IntPtr endpointFormat, IntPtr mixFormat);
        [PreserveSig] int GetProcessingPeriod([MarshalAs(UnmanagedType.LPWStr)] string id, int def, out long a, out long b);
        [PreserveSig] int SetProcessingPeriod([MarshalAs(UnmanagedType.LPWStr)] string id, ref long p);
        [PreserveSig] int GetShareMode([MarshalAs(UnmanagedType.LPWStr)] string id, out int mode);
        [PreserveSig] int SetShareMode([MarshalAs(UnmanagedType.LPWStr)] string id, ref int mode);
        [PreserveSig] int GetPropertyValue([MarshalAs(UnmanagedType.LPWStr)] string id, ref PROPERTYKEY k, out PROPVARIANT v);
        [PreserveSig] int SetPropertyValue([MarshalAs(UnmanagedType.LPWStr)] string id, ref PROPERTYKEY k, ref PROPVARIANT v);
        [PreserveSig] int SetEndpointVisibility([MarshalAs(UnmanagedType.LPWStr)] string id, int vis);
    }

    // ================= 核心类 =================
    public sealed class ExclusiveAudio : IDisposable
    {
        // 常见错误码
        public const int E_DEVICE_IN_USE = unchecked((int)0x8889000A);
        public const int E_UNSUPPORTED_FORMAT = unchecked((int)0x88890008);
        public const int E_EXCLUSIVE_NOT_ALLOWED = unchecked((int)0x8889000E);

        public static readonly Guid IID_AC = new Guid("1CB9AD4C-DBFA-4C32-B178-C2F568A703B2");
        public static readonly Guid IID_RC = new Guid("F294ACFC-3146-4483-A7BF-ADDCA7C260E2");
        public static readonly Guid IID_CLK = new Guid("CD63314F-3FBA-4A1B-812C-EF96358728E7");
        public static readonly Guid SUB_PCM = new Guid("00000001-0000-0010-8000-00AA00389B71");

        private readonly IMMDevice _dev;
        private readonly IPolicyConfig _pc;
        private IAudioClient _client;
        private IAudioRenderClient _render;
        private IAudioClock _clock;
        private IntPtr _fmt;
        private uint _frames;

        public string DeviceId { get; private set; }
        public int Rate { get; private set; }
        public int Container { get; private set; }
        public int Valid { get; private set; }
        public string LastError { get; private set; }

        public Action<string> Log = s => Console.WriteLine("  " + s);

        private ExclusiveAudio(IMMDevice dev, string id, IPolicyConfig pc)
        {
            _dev = dev; DeviceId = id; _pc = pc;
        }

        // ---- 找端点（按 GUID 片段匹配）----
        public static ExclusiveAudio Find(string idPart)
        {
            var en = (IMMDeviceEnumerator)(new MMDeviceEnumerator());
            IMMDeviceCollection col; en.EnumAudioEndpoints(0, 1, out col);
            int n; col.GetCount(out n);
            for (int i = 0; i < n; i++)
            {
                IMMDevice d; col.Item(i, out d);
                string id; d.GetId(out id);
                if (id.IndexOf(idPart, StringComparison.OrdinalIgnoreCase) >= 0)
                {
                    var pc = (IPolicyConfig)(new CPolicyConfigClient());
                    return new ExclusiveAudio(d, id, pc);
                }
            }
            return null;
        }

        public static void List()
        {
            var en = (IMMDeviceEnumerator)(new MMDeviceEnumerator());
            IMMDeviceCollection col; en.EnumAudioEndpoints(0, 1, out col);
            int n; col.GetCount(out n);
            for (int i = 0; i < n; i++)
            {
                IMMDevice d; col.Item(i, out d);
                string id; d.GetId(out id);
                Console.WriteLine(id);
            }
        }

        // ---- 构造 WAVEFORMATEXTENSIBLE ----
        private static IntPtr MakeFmt(int rate, int container, int valid, short ch)
        {
            var wf = new WAVEFORMATEXTENSIBLE();
            wf.Format.wFormatTag = 0xFFFE;
            wf.Format.nChannels = (ushort)ch;
            wf.Format.nSamplesPerSec = (uint)rate;
            wf.Format.nBlockAlign = (ushort)(ch * container / 8);
            wf.Format.nAvgBytesPerSec = (uint)(rate * wf.Format.nBlockAlign);
            wf.Format.wBitsPerSample = (ushort)container;
            wf.Format.cbSize = 22;
            wf.wValidBitsPerSample = (ushort)valid;
            wf.dwChannelMask = 3;
            wf.SubFormat = SUB_PCM;
            IntPtr p = Marshal.AllocCoTaskMem(Marshal.SizeOf(typeof(WAVEFORMATEXTENSIBLE)));
            Marshal.StructureToPtr(wf, p, false);
            return p;
        }

        // ---- 读设备当前默认格式 ----
        public int GetDeviceRate(out int bits, out int validBits)
        {
            bits = 0; validBits = 0;
            IntPtr p;
            if (_pc.GetDeviceFormat(DeviceId, 0, out p) != 0 || p == IntPtr.Zero) return 0;
            var w = (WAVEFORMATEXTENSIBLE)Marshal.PtrToStructure(p, typeof(WAVEFORMATEXTENSIBLE));
            Marshal.FreeCoTaskMem(p);
            bits = w.Format.wBitsPerSample;
            validBits = (w.Format.wFormatTag == 0xFFFE) ? w.wValidBitsPerSample : w.Format.wBitsPerSample;
            return (int)w.Format.nSamplesPerSec;
        }

        // ---- 空闲改速率（16 位；不会触发那个 use-after-free）----
        public bool EnsureDeviceRate(int rate)
        {
            for (int attempt = 1; attempt <= 3; attempt++)
            {
                IntPtr f = MakeFmt(rate, 16, 16, 2);
                int hr = _pc.SetDeviceFormat(DeviceId, f, f);
                Marshal.FreeCoTaskMem(f);

                if (hr != 0)
                {
                    Log(string.Format("SetDeviceFormat({0} Hz) 失败 0x{1:X8}", rate, hr));
                    Thread.Sleep(600);
                    continue;
                }

                // 回读确认
                for (int i = 0; i < 10; i++)
                {
                    int b, vb;
                    if (GetDeviceRate(out b, out vb) == rate)
                    {
                        Log(string.Format("设备速率已设为 {0} Hz（{1}/{2}）", rate, b, vb));
                        Thread.Sleep(300);   // 再稳一下
                        return true;
                    }
                    Thread.Sleep(200);
                }
                Log("改速率后回读不符，重试");
            }
            return false;
        }

        // ---- 独占开流：格式阶梯 + 退避 ----
        public bool Open(int rate, int seconds = 2)
        {
            var ladder = new[] { new[] { 32, 24 }, new[] { 32, 16 }, new[] { 16, 16 } };
            int delay = 1000;

            Rate = rate;
            foreach (var lv in ladder)
            {
                int container = lv[0], valid = lv[1];

                for (int attempt = 1; attempt <= 3; attempt++)
                {
                    // 每次都用新实例（IAudioClient 一次性）
                    object o;
                    Guid iid = IID_AC;
                    if (_dev.Activate(ref iid, 23, IntPtr.Zero, out o) != 0)
                    {
                        LastError = "Activate 失败"; return false;
                    }
                    var ac = (IAudioClient)o;
                    _fmt = MakeFmt(rate, container, valid, 2);

                    int hr = ac.Initialize(1, 0, 200000, 0, _fmt, IntPtr.Zero);
                    if (hr == 0)
                    {
                        _client = ac;
                        Container = container; Valid = valid;
                        Log(string.Format("独占开流成功：{0} Hz / 容器 {1} / 有效 {2}（第 {3} 次尝试）",
                                          rate, container, valid, attempt));
                        return true;
                    }

                    Marshal.FreeCoTaskMem(_fmt); _fmt = IntPtr.Zero;
                    Marshal.ReleaseComObject(ac);
                    LastError = string.Format("Initialize 失败 0x{0:X8}", hr);
                    Log(string.Format("  {0}/{1} @{2}Hz → 0x{3:X8}", container, valid, rate, hr));

                    // 只有"临时性"错误值得等
                    if (hr != E_DEVICE_IN_USE && hr != E_UNSUPPORTED_FORMAT)
                        break;

                    Thread.Sleep(delay);
                    delay = Math.Min(delay * 2, 4000);
                }
            }
            LastError = "所有格式均失败";
            return false;
        }

        // ---- 播放测试音（验证时钟是否推进）----
        public bool PlayTone(int seconds, double freq = 440, double amp = 0.2)
        {
            uint frames;
            if (_client.GetBufferSize(out frames) != 0) return false;
            _frames = frames;

            object o; Guid g = IID_RC;
            if (_client.GetService(ref g, out o) != 0) return false;
            _render = (IAudioRenderClient)o;

            object c; Guid gc = IID_CLK;
            bool haveClock = _client.GetService(ref gc, out c) == 0;
            _clock = haveClock ? (IAudioClock)c : null;

            long pos0 = 0, q;
            if (_clock != null) _clock.GetPosition(out pos0, out q);

            if (_client.Start() != 0) return false;

            var sw = Stopwatch.StartNew();
            long phase = 0;
            while (sw.Elapsed.TotalSeconds < seconds)
            {
                uint pad;
                _client.GetCurrentPadding(out pad);
                uint avail = frames - pad;
                if (avail == 0) { Thread.Sleep(2); continue; }

                IntPtr data;
                _render.GetBuffer(avail, out data);
                int bytesPerSample = Container / 8;
                int n = (int)(avail * bytesPerSample * 2);
                byte[] buf = new byte[n];
                for (int i = 0; i < n; i += bytesPerSample * 2)
                {
                    double t = (phase + i / (bytesPerSample * 2)) / (double)Rate;
                    double s = Math.Sin(2 * Math.PI * freq * t) * amp;
                    if (bytesPerSample == 4)
                    {
                        int v = (int)(s * 0x7FFFFF00L);        // 24-in-32
                        buf[i] = (byte)v; buf[i + 1] = (byte)(v >> 8);
                        buf[i + 2] = (byte)(v >> 16); buf[i + 3] = (byte)(v >> 24);
                        buf[i + 4] = buf[i]; buf[i + 5] = buf[i + 1];
                        buf[i + 6] = buf[i + 2]; buf[i + 7] = buf[i + 3];
                    }
                    else
                    {
                        short v = (short)(s * 30000);
                        buf[i] = (byte)v; buf[i + 1] = (byte)(v >> 8);
                        buf[i + 2] = buf[i]; buf[i + 3] = buf[i + 1];
                    }
                }
                Marshal.Copy(buf, 0, data, n);
                _render.ReleaseBuffer(avail, 0);
                phase += avail;
                Thread.Sleep(1);
            }

            long pos1 = 0;
            if (_clock != null) _clock.GetPosition(out pos1, out q);
            _client.Stop();

            double playedMs = 0;
            if (_clock != null)
            {
                long fq; _clock.GetFrequency(out fq);
                if (fq > 0) playedMs = (pos1 - pos0) * 1000.0 / fq;
            }
            Log(string.Format("时钟推进 {0:N0} 帧 ≈ {1:N0} ms（目标 {2:N0} ms）",
                              pos1 - pos0, playedMs, seconds * 1000.0));
            return (pos1 - pos0) > 0;
        }

        public void Dispose()
        {
            try { if (_client != null) { _client.Stop(); Marshal.ReleaseComObject(_client); } } catch { }
            try { if (_render != null) Marshal.ReleaseComObject(_render); } catch { }
            try { if (_fmt != IntPtr.Zero) Marshal.FreeCoTaskMem(_fmt); } catch { }
        }
    }

    // ================= 测试入口 =================
    public static class Program
    {
        public static int Main(string[] args)
        {
            if (args.Length == 0 || args[0] == "--list")
            {
                ExclusiveAudio.List();
                return 0;
            }

            string idPart = args[0];
            var au = ExclusiveAudio.Find(idPart);
            if (au == null) { Console.WriteLine("找不到端点: " + idPart); return 2; }

            Console.WriteLine("端点: " + au.DeviceId);
            int bits, vb;
            int cur = au.GetDeviceRate(out bits, out vb);
            Console.WriteLine(string.Format("当前默认格式: {0} Hz / {1}/{2}", cur, bits, vb));

            int wantRate;
            if (args.Length >= 2 && args[1] != "--auto") wantRate = int.Parse(args[1]);
            else wantRate = cur;
            int secs = (args.Length >= 3) ? int.Parse(args[2]) : 2;

            // ① 速率不对就先空闲改速率
            if (wantRate != cur)
            {
                if (!au.EnsureDeviceRate(wantRate))
                {
                    Console.WriteLine("改速率失败，改按当前速率播放");
                    wantRate = cur;
                }
            }
            else
            {
                Console.WriteLine("设备已在目标速率，无需改动");
            }

            // ② 独占开流
            if (!au.Open(wantRate, secs))
            {
                Console.WriteLine("独占开流失败: " + au.LastError);
                return 1;
            }

            // ③ 验证时钟
            bool ok = au.PlayTone(secs);
            au.Dispose();
            Console.WriteLine(ok ? "✅ 播放正常" : "❌ 无时钟推进");
            return ok ? 0 : 3;
        }
    }
}
