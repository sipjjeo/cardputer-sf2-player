using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Text;

// Cardputer-ADV SF2 换库 & 烧录工具 —— 6MB 分区专用版
// 1) 把 .sf2 补齐成 soundfile 分区镜像（0x5F0000 字节，0xFF 填充）
// 2) 调 esptool 把镜像写到 0x210000（可选连固件主体一起烧）
static class BankTool6MB
{
    const int PART_SIZE = 0x5F0000;   // 6,225,920 B
    const int PART_ADDR = 0x210000;   // soundfile 分区偏移
    const int APP_ADDR = 0x10000;     // factory 应用偏移
    const int RAM_BUDGET = 60000;     // 索引 RAM 经验上限（超出会在设备上挤爆堆）

    static string s_exeDir;
    static string s_sf2Dir;
    static string s_buildDir;

    static int Main(string[] args)
    {
        int rc;
        try
        {
            rc = MainCore(args);
        }
        catch (Exception ex)
        {
            Console.WriteLine();
            Console.WriteLine("运行出错: " + ex.Message);
            rc = 1;
        }
        /* double clicked from Explorer: keep the window open so the message is readable */
        if (!Console.IsInputRedirected && !HasFlag(args, "--quiet-exit"))
        {
            Console.WriteLine();
            Console.Write("按回车键退出...");
            try { Console.ReadLine(); } catch { }
        }
        return rc;
    }

    static bool HasFlag(string[] a, string f)
    {
        foreach (var s in a) if (s == f) return true;
        return false;
    }

    static int MainCore(string[] args)
    {
        try { Console.OutputEncoding = Encoding.UTF8; } catch { }
        Console.WriteLine("Cardputer-ADV SF2 换库烧录工具  ·  6MB 分区版 (0x5F0000 / 5.94 MB)");
        s_exeDir = AppDomain.CurrentDomain.BaseDirectory.TrimEnd('\\');
        s_sf2Dir = Path.Combine(s_exeDir, "sf2");
        s_buildDir = Path.Combine(s_exeDir, "build");
        if (!Directory.Exists(s_sf2Dir))
        {
            /* exe dropped next to the project root: use ..\sf2 */
            string up = Path.GetFullPath(Path.Combine(s_exeDir, ".."));
            string upSf2 = Path.Combine(up, "sf2");
            s_sf2Dir = Directory.Exists(upSf2) ? upSf2 : s_exeDir;
        }

        string bank = null, port = null, outPath = null, appBin = null;
        bool noFlash = false, wantApp = false, listOnly = false;

        for (int i = 0; i < args.Length; i++)
        {
            string a = args[i];
            if (a == "--list") listOnly = true;
            else if (a == "--no-flash") noFlash = true;
            else if (a == "--with-app") wantApp = true;
            else if ((a == "-p" || a == "--port") && i + 1 < args.Length) port = args[++i];
            else if ((a == "-o" || a == "--out") && i + 1 < args.Length) outPath = args[++i];
            else if (a == "--app" && i + 1 < args.Length) appBin = args[++i];
            else if (!a.StartsWith("-")) bank = a;
        }

        List<string> banks = CollectBanks();
        if (banks.Count == 0)
        {
            Console.WriteLine("没找到 .sf2 文件。请把音色库放到以下任一位置后重试：");
            Console.WriteLine("  " + s_exeDir + "\\sf2\\");
            Console.WriteLine("  " + s_exeDir);
            Console.WriteLine("  " + Path.GetFullPath(Path.Combine(s_exeDir, "..")) + "\\sf2\\");
            return 2;
        }

        if (listOnly)
        {
            PrintList(banks);
            return 0;
        }

        if (bank == null)
        {
            PrintList(banks);
            Console.Write("选择要写入的编号 (回车=取消): ");
            string line = Console.ReadLine();
            int idx;
            if (!int.TryParse((line ?? "").Trim(), out idx) || idx < 1 || idx > banks.Count)
            {
                Console.WriteLine("已取消。");
                return 0;
            }
            bank = banks[idx - 1];
        }
        else if (!File.Exists(bank))
        {
            string guess = Path.Combine(s_sf2Dir, bank);
            if (File.Exists(guess)) bank = guess;
            else
            {
                Console.WriteLine("找不到文件: " + bank);
                return 2;
            }
        }

        Sf2Stats st;
        string err;
        if (!TryInspect(bank, out st, out err))
        {
            Console.WriteLine("这不是可用的 SF2: " + err);
            return 3;
        }

        Console.WriteLine();
        Console.WriteLine("音色库 : " + Path.GetFileName(bank));
        Console.WriteLine("大小   : " + Fmt(st.SizeBytes) + "  (分区上限 " + Fmt(PART_SIZE) + ")");
        Console.WriteLine("结构   : " + st.Presets + " presets / " + st.Insts + " instr / " + st.Samples + " samples / " + st.Izones + " zones");
        Console.WriteLine("索引RAM: 约 " + Fmt(st.IndexRam) + "  采样率: " + st.RateText);
        if (st.IndexRam > RAM_BUDGET)
            Console.WriteLine("警告   : 索引偏大，设备侧可用堆可能不够（当前库约 36 KB），建议先小音量试播。");
        Console.WriteLine();

        if (outPath == null) outPath = Path.Combine(s_buildDir, "soundfile.bin");
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(outPath)));

        if (!MakeImage(bank, outPath))
            return 4;
        Console.WriteLine("镜像   : " + outPath + "  (" + new FileInfo(outPath).Length.ToString("N0", CultureInfo.InvariantCulture) + " B)");

        if (noFlash)
        {
            Console.WriteLine("已跳过烧录（--no-flash）。");
            return 0;
        }

        if (port == null)
        {
            Console.Write("串口 [默认 COM8]: ");
            string p = Console.ReadLine();
            port = string.IsNullOrWhiteSpace(p) ? "COM8" : p.Trim();
        }

        if (appBin == null)
        {
            string auto = Path.Combine(s_exeDir, "firmware\\build\\cardputer_sf2_player.bin");
            if (File.Exists(auto)) appBin = auto;
        }
        if (appBin != null && !wantApp)
        {
            if (File.Exists(appBin))
            {
                Console.Write("同时重烧固件主体(" + Path.GetFileName(appBin) + ")? (y/N): ");
                string y = Console.ReadLine();
                wantApp = (y ?? "").Trim().ToLower() == "y";
            }
            else appBin = null;
        }
        if (!wantApp) appBin = null;

        return Flash(port, outPath, appBin);
    }

    // ---------------- 列表 ----------------

    static List<string> CollectBanks()
    {
        var list = new List<string>();
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        string up = Path.GetFullPath(Path.Combine(s_exeDir, ".."));
        string cwd = Directory.GetCurrentDirectory();
        string[] dirs = new string[]
        {
            s_sf2Dir, s_exeDir,
            Path.Combine(s_exeDir, "sf2"),
            Path.Combine(up, "sf2"), up,
            Path.Combine(cwd, "sf2"), cwd
        };
        foreach (var d in dirs)
        {
            try
            {
                if (!Directory.Exists(d)) continue;
                foreach (var f in Directory.GetFiles(d, "*.sf2"))
                {
                    string full = Path.GetFullPath(f);
                    if (seen.Add(full)) list.Add(full);
                }
                foreach (var f in Directory.GetFiles(d, "*.SF2"))
                {
                    string full = Path.GetFullPath(f);
                    if (seen.Add(full)) list.Add(full);
                }
            }
            catch { }
        }
        list.Sort(StringComparer.OrdinalIgnoreCase);
        return list;
    }

    static void PrintList(List<string> banks)
    {
        Console.WriteLine("音色库目录: " + s_sf2Dir);
        Console.WriteLine("分区上限  : " + Fmt(PART_SIZE) + " (0x5F0000)   烧录偏移 0x210000");
        Console.WriteLine();
        Console.WriteLine("  #  文件                                        大小      RAM估   presets/zones");
        for (int i = 0; i < banks.Count; i++)
        {
            Sf2Stats st; string err;
            string name = Path.GetFileName(banks[i]);
            if (name.Length > 40) name = name.Substring(0, 37) + "...";
            if (TryInspect(banks[i], out st, out err))
            {
                Console.WriteLine(string.Format(CultureInfo.InvariantCulture,
                    " {0,2}  {1,-42} {2,7}  {3,7}   {4}/{5}{6}",
                    i + 1, name, Fmt(st.SizeBytes), Fmt(st.IndexRam), st.Presets, st.Izones,
                    st.SizeBytes > PART_SIZE ? "  装不下" : ""));
            }
            else
            {
                Console.WriteLine(string.Format(" {0,2}  {1,-42} 无法解析: {2}", i + 1, name, err));
            }
        }
        Console.WriteLine();
    }

    // ---------------- SF2 体检 ----------------

    class Sf2Stats
    {
        public int SizeBytes;
        public int Presets, Insts, Samples, Izones;
        public int IndexRam;
        public string RateText = "-";
    }

    static uint U32(byte[] b, int o)
    {
        return (uint)(b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24));
    }
    static int I16(byte[] b, int o)
    {
        return (short)(b[o] | (b[o + 1] << 8));
    }
    static int U16(byte[] b, int o)
    {
        return b[o] | (b[o + 1] << 8);
    }

    static bool TryInspect(string path, out Sf2Stats st, out string err)
    {
        st = new Sf2Stats();
        err = null;
        byte[] d;
        try { d = File.ReadAllBytes(path); }
        catch (Exception e) { err = e.Message; return false; }
        st.SizeBytes = d.Length;
        if (d.Length < 64 || Encoding.ASCII.GetString(d, 0, 4) != "RIFF" ||
            Encoding.ASCII.GetString(d, 8, 4) != "sfbk")
        {
            err = "不是 RIFF/sfbk 结构";
            return false;
        }
        // 收集 pdta 下的子块
        var ch = new Dictionary<string, int[]>();
        uint riff = U32(d, 4);
        int end = (int)Math.Min(d.Length, riff + 8);
        Walk(d, 12, end, ch);
        foreach (var k in new string[] { "phdr", "pbag", "pgen", "inst", "ibag", "igen", "shdr" })
            if (!ch.ContainsKey(k)) { err = "缺少 " + k + " 块"; return false; }

        int phdrO = ch["phdr"][0], phdrN = ch["phdr"][1] / 38;
        int pbagN = ch["pbag"][1] / 4;
        int pgenO = ch["pgen"][0], pgenN = ch["pgen"][1] / 4;
        int instO = ch["inst"][0], instN = ch["inst"][1] / 22;
        int ibagN = ch["ibag"][1] / 4;
        int igenO = ch["igen"][0], igenN = ch["igen"][1] / 4;
        int shdrO = ch["shdr"][0], shdrN = ch["shdr"][1] / 46;
        if (phdrN < 2 || ibagN < 2 || shdrN < 2) { err = "块长度异常"; return false; }

        var pbag = new int[pbagN, 2];
        for (int i = 0; i < pbagN; i++) { pbag[i, 0] = U16(d, ch["pbag"][0] + i * 4); pbag[i, 1] = U16(d, ch["pbag"][0] + i * 4 + 2); }
        var ibag = new int[ibagN, 2];
        for (int i = 0; i < ibagN; i++) { ibag[i, 0] = U16(d, ch["ibag"][0] + i * 4); ibag[i, 1] = U16(d, ch["ibag"][0] + i * 4 + 2); }
        var instBag = new int[instN];
        for (int i = 0; i < instN; i++) instBag[i] = U16(d, instO + i * 22 + 20);
        var phBag = new int[phdrN];
        var phBank = new int[phdrN];
        var phProg = new int[phdrN];
        for (int i = 0; i < phdrN; i++)
        {
            phProg[i] = U16(d, phdrO + i * 38 + 20);
            phBank[i] = U16(d, phdrO + i * 38 + 22);
            phBag[i] = U16(d, phdrO + i * 38 + 24);
        }

        int izones = 0;
        var usedSamples = new HashSet<int>();
        var banksUsed = new HashSet<string>();
        for (int pi = 0; pi < phdrN - 1; pi++)
        {
            int z0 = phBag[pi], z1 = phBag[pi + 1];
            if (z1 > pbagN) z1 = pbagN;
            for (int zi = z0; zi < z1; zi++)
            {
                int g0 = pbag[zi, 0];
                int g1 = (zi + 1 < pbagN) ? pbag[zi + 1, 0] : pgenN;
                int instId = -1;
                for (int gi = g0; gi < g1 && gi < pgenN; gi++)
                {
                    int op = U16(d, pgenO + gi * 4);
                    if (op == 41) instId = U16(d, pgenO + gi * 4 + 2);
                }
                if (instId < 0 || instId >= instN) continue;
                int i0 = instBag[instId];
                int i1 = (instId + 1 < instN) ? instBag[instId + 1] : ibagN;
                if (i1 > ibagN) i1 = ibagN;
                for (int zz = i0; zz < i1; zz++)
                {
                    izones++;
                    int b0 = ibag[zz, 0];
                    int b1 = (zz + 1 < ibagN) ? ibag[zz + 1, 0] : igenN;
                    for (int gi = b0; gi < b1 && gi < igenN; gi++)
                    {
                        int op = U16(d, igenO + gi * 4);
                        if (op == 53) usedSamples.Add(U16(d, igenO + gi * 4 + 2));
                    }
                }
            }
        }

        st.Presets = phdrN - 1;
        st.Insts = instN - 1;
        st.Samples = shdrN - 1;
        st.Izones = izones;
        // 与固件结构对齐：sample 22B / izone 16B / inst 4B / pzone 10B / preset 8B
        st.IndexRam = st.Samples * 22 + izones * 16 + st.Insts * 4 + (pbagN - 1) * 10 + st.Presets * 8;

        var rates = new Dictionary<int, int>();
        for (int i = 0; i < shdrN - 1; i++)
        {
            int r = (int)U32(d, shdrO + i * 46 + 36);
            if (!rates.ContainsKey(r)) rates[r] = 0;
            rates[r]++;
        }
        var parts = new List<string>();
        foreach (var kv in rates) parts.Add(kv.Key + "Hz x" + kv.Value);
        parts.Sort();
        st.RateText = string.Join(", ", parts.ToArray());
        return true;
    }

    static void Walk(byte[] d, int off, int end, Dictionary<string, int[]> ch)
    {
        while (off + 8 <= end)
        {
            string id = Encoding.ASCII.GetString(d, off, 4);
            uint size = U32(d, off + 4);
            if (size > (uint)(end - off - 8)) return;
            int body = off + 8;
            if (id == "LIST" && size >= 4)
            {
                Walk(d, body + 4, body + (int)size, ch);
            }
            else if (id == "shdr" || id == "phdr" || id == "inst" || id == "ibag" ||
                     id == "igen" || id == "pbag" || id == "pgen" || id == "smpl")
            {
                if (!ch.ContainsKey(id)) ch[id] = new int[] { body, (int)size };
            }
            off = body + (int)size + ((int)size & 1);
        }
    }

    // ---------------- 生成镜像 ----------------

    static bool MakeImage(string sf2Path, string outPath)
    {
        byte[] src;
        try { src = File.ReadAllBytes(sf2Path); }
        catch (Exception e) { Console.WriteLine("读取失败: " + e.Message); return false; }

        if (src.Length > PART_SIZE)
        {
            Console.WriteLine("装不下: " + Fmt(src.Length) + " > 分区 " + Fmt(PART_SIZE));
            return false;
        }
        byte[] img = new byte[PART_SIZE];
        for (int i = 0; i < PART_SIZE; i++) img[i] = 0xFF;
        Buffer.BlockCopy(src, 0, img, 0, src.Length);
        try
        {
            File.WriteAllBytes(outPath, img);
        }
        catch (Exception e) { Console.WriteLine("写入失败: " + e.Message); return false; }

        // 回读校验
        var fi = new FileInfo(outPath);
        if (fi.Length != PART_SIZE) { Console.WriteLine("镜像长度异常: " + fi.Length); return false; }
        return true;
    }

    // ---------------- 烧录 ----------------

    static string FindPython()
    {
        string env = Environment.GetEnvironmentVariable("IDF_PYTHON_ENV_PATH");
        if (!string.IsNullOrEmpty(env))
        {
            string p = Path.Combine(env, "Scripts\\python.exe");
            if (File.Exists(p)) return p;
            p = Path.Combine(env, "python.exe");
            if (File.Exists(p)) return p;
        }
        foreach (var root in new string[] { "C:\\Espressif\\python_env", "D:\\Espressif\\python_env" })
        {
            if (!Directory.Exists(root)) continue;
            var dirs = Directory.GetDirectories(root);
            Array.Sort(dirs);
            for (int i = dirs.Length - 1; i >= 0; i--)
            {
                string p = Path.Combine(dirs[i], "Scripts\\python.exe");
                if (File.Exists(p)) return p;
            }
        }
        return "python";
    }

    static int Flash(string port, string image, string appBin)
    {
        string py = FindPython();
        var sb = new StringBuilder();
        sb.Append("-m esptool -p ").Append(port).Append(" -b 921600 --chip esp32s3 write_flash ");
        if (appBin != null) sb.Append("0x10000 \"").Append(appBin).Append("\" ");
        sb.Append("0x210000 \"").Append(image).Append("\"");

        Console.WriteLine();
        Console.WriteLine("烧录   : " + port + (appBin != null ? "  (固件主体 + 音色库)" : "  (仅音色库)"));
        Console.WriteLine("命令   : " + py + " " + sb);
        Console.WriteLine();

        var psi = new ProcessStartInfo(py, sb.ToString());
        psi.UseShellExecute = false;
        psi.RedirectStandardOutput = true;
        psi.RedirectStandardError = true;
        psi.CreateNoWindow = true;
        try
        {
            using (var p = Process.Start(psi))
            {
                p.OutputDataReceived += delegate (object s, DataReceivedEventArgs e)
                { if (e.Data != null) Console.WriteLine(e.Data); };
                p.ErrorDataReceived += delegate (object s, DataReceivedEventArgs e)
                { if (e.Data != null) Console.WriteLine(e.Data); };
                p.BeginOutputReadLine();
                p.BeginErrorReadLine();
                p.WaitForExit();
                Console.WriteLine();
                Console.WriteLine(p.ExitCode == 0 ? "烧录完成，设备会自动复位。" : "烧录失败，退出码 " + p.ExitCode);
                return p.ExitCode;
            }
        }
        catch (Exception e)
        {
            Console.WriteLine("无法启动 esptool: " + e.Message);
            Console.WriteLine("请确认已安装 ESP-IDF（需要 python -m esptool 可用）。");
            return 5;
        }
    }

    static string Fmt(long n)
    {
        if (n >= 1024 * 1024) return (n / 1048576.0).ToString("0.00", CultureInfo.InvariantCulture) + " MB";
        if (n >= 1024) return (n / 1024.0).ToString("0.0", CultureInfo.InvariantCulture) + " KB";
        return n + " B";
    }
}


