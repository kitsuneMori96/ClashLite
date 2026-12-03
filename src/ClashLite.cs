using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;
using System.Web.Script.Serialization;
using Microsoft.Win32;

namespace ClashLite
{
    internal static class Paths
    {
        public static string ExeDir { get { return AppDomain.CurrentDomain.BaseDirectory; } }

        public static string DataDir
        {
            get
            {
                string d = Environment.GetEnvironmentVariable("CLASHLITE_HOME");
                if (string.IsNullOrEmpty(d))
                    d = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "ClashLite");
                Directory.CreateDirectory(d);
                return d;
            }
        }

        public static string SettingsFile { get { return Path.Combine(DataDir, "settings.json"); } }
        public static string ConfigFile { get { return Path.Combine(DataDir, "config.yaml"); } }
        public static string ProfileFile { get { return Path.Combine(DataDir, "profile.yaml"); } }
        public static string LogFile { get { return Path.Combine(DataDir, "clashlite.log"); } }
        public static string CoreLog { get { return Path.Combine(DataDir, "core.log"); } }
        public static string CoreExe { get { return Path.Combine(ExeDir, "mihomo.exe"); } }
        public static string CmdOut { get { return Path.Combine(DataDir, "cmd_out.txt"); } }
        public static string SelfTestOut { get { return Path.Combine(DataDir, "selftest.txt"); } }

        private static readonly object logLock = new object();

        public static void Log(string msg)
        {
            try
            {
                lock (logLock)
                    File.AppendAllText(LogFile, DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss ") + msg + Environment.NewLine, Encoding.UTF8);
            }
            catch { }
        }

        public static void Log(string fmt, params object[] args)
        {
            Log(string.Format(fmt, args));
        }

        public static void AppendCoreLog(string line)
        {
            if (line == null) return;
            try
            {
                lock (logLock)
                    File.AppendAllText(CoreLog, line + Environment.NewLine, Encoding.UTF8);
            }
            catch { }
        }
    }

    internal class Settings
    {
        public string SubscriptionUrl = "";
        public int MixedPort = 7890;
        public int ControllerPort = 9090;
        public string ControllerSecret = "clashlite";
        public string SubscriptionUserAgent = "clash-verge/v2.5.10";

        public static Settings Load()
        {
            try
            {
                if (File.Exists(Paths.SettingsFile))
                {
                    JavaScriptSerializer js = new JavaScriptSerializer();
                    Settings s = js.Deserialize<Settings>(File.ReadAllText(Paths.SettingsFile, Encoding.UTF8));
                    if (s != null)
                    {
                        if (string.IsNullOrEmpty(s.ControllerSecret)) s.ControllerSecret = "clashlite";
                        if (string.IsNullOrEmpty(s.SubscriptionUserAgent)) s.SubscriptionUserAgent = "clash-verge/v2.5.10";
                        if (s.MixedPort <= 0) s.MixedPort = 7890;
                        if (s.ControllerPort <= 0) s.ControllerPort = 9090;
                        return s;
                    }
                }
            }
            catch (Exception ex) { Paths.Log("settings load failed: " + ex.Message); }
            Settings d = new Settings();
            d.Save();
            return d;
        }

        public void Save()
        {
            JavaScriptSerializer js = new JavaScriptSerializer();
            File.WriteAllText(Paths.SettingsFile, js.Serialize(this), new UTF8Encoding(false));
        }
    }

    internal static class ConfigBuilder
    {
        private static readonly HashSet<string> Strip = new HashSet<string>(StringComparer.Ordinal) {
            "port", "socks-port", "mixed-port", "redir-port", "tproxy-port",
            "allow-lan", "bind-address", "mode", "log-level", "ipv6", "unified-delay",
            "external-controller", "external-controller-tls", "external-controller-unix",
            "external-controller-pipe", "external-controller-cors", "external-ui",
            "external-ui-name", "external-ui-url", "secret", "geodata-mode",
            "geodata-loader", "geox-url", "geo-auto-update", "keep-alive-interval",
            "find-process-mode", "tun", "sniffer", "interface-name",
            "Proxy", "Proxy Group", "Rules"
        };

        private static string TopLevelKey(string line)
        {
            if (line == null || line.Length == 0) return null;
            char c0 = line[0];
            if (c0 == ' ' || c0 == '\t' || c0 == '#' || c0 == '-') return null;
            int idx = line.IndexOf(':');
            if (idx <= 0) return null;
            string key = line.Substring(0, idx).Trim();
            if (key.Length == 0 || key.Length > 40) return null;
            foreach (char c in key)
            {
                if (!char.IsLetterOrDigit(c) && c != '-' && c != '_' && c != ' ') return null;
            }
            return key;
        }

        public static string Rebuild(string rawProfile, Settings s)
        {
            StringBuilder sb = new StringBuilder();
            sb.AppendLine("# generated by ClashLite - rebuilt on subscription update");
            sb.AppendLine("mixed-port: " + s.MixedPort);
            sb.AppendLine("allow-lan: false");
            sb.AppendLine("bind-address: 127.0.0.1");
            sb.AppendLine("mode: rule");
            sb.AppendLine("log-level: info");
            sb.AppendLine("ipv6: false");
            sb.AppendLine("external-controller: 127.0.0.1:" + s.ControllerPort);
            sb.AppendLine("secret: \"" + s.ControllerSecret.Replace("\"", "") + "\"");
            sb.AppendLine("geo-auto-update: false");
            sb.AppendLine();
            string[] lines = rawProfile.Replace("\r\n", "\n").Split('\n');
            bool skippingBlock = false;
            foreach (string line in lines)
            {
                string key = TopLevelKey(line);
                if (key != null && Strip.Contains(key))
                {
                    skippingBlock = true;
                    continue;
                }
                if (skippingBlock)
                {
                    if (line.Length == 0) continue;
                    char c = line[0];
                    if (c == ' ' || c == '\t') continue;
                    skippingBlock = false;
                }
                sb.AppendLine(line);
            }
            return sb.ToString();
        }
    }

    internal class Group
    {
        public string Name;
        public string Type;
        public string Now;
        public List<string> All = new List<string>();
    }

    internal class Core
    {
        private Process proc;
        private readonly Settings s;
        private readonly string configPath;

        public Core(Settings s) : this(s, Paths.ConfigFile) { }

        public Core(Settings s, string configPath)
        {
            this.s = s;
            this.configPath = configPath;
        }

        public bool Running
        {
            get
            {
                try { return proc != null && !proc.HasExited; }
                catch { return false; }
            }
        }

        public int Pid
        {
            get { try { return proc != null && !proc.HasExited ? proc.Id : 0; } catch { return 0; } }
        }

        public bool Start()
        {
            if (Running) return true;
            if (!File.Exists(Paths.CoreExe)) { Paths.Log("core exe missing: " + Paths.CoreExe); return false; }
            if (!File.Exists(configPath)) { Paths.Log("config missing: " + configPath); return false; }
            if (WaitPort(s.MixedPort, 300)) { Paths.Log("mixed port " + s.MixedPort + " already in use"); return false; }
            try
            {
                try { if (File.Exists(Paths.CoreLog)) File.Delete(Paths.CoreLog); } catch { }
                ProcessStartInfo psi = new ProcessStartInfo();
                psi.FileName = Paths.CoreExe;
                psi.Arguments = "-d \"" + Paths.DataDir + "\" -f \"" + configPath + "\"";
                psi.WorkingDirectory = Paths.ExeDir;
                psi.UseShellExecute = false;
                psi.CreateNoWindow = true;
                psi.RedirectStandardOutput = true;
                psi.RedirectStandardError = true;
                psi.StandardOutputEncoding = Encoding.UTF8;
                psi.StandardErrorEncoding = Encoding.UTF8;
                proc = new Process();
                proc.StartInfo = psi;
                proc.OutputDataReceived += delegate(object o, DataReceivedEventArgs e) { Paths.AppendCoreLog(e.Data); };
                proc.ErrorDataReceived += delegate(object o, DataReceivedEventArgs e) { Paths.AppendCoreLog(e.Data); };
                proc.Start();
                proc.BeginOutputReadLine();
                proc.BeginErrorReadLine();
                Paths.Log("core started pid=" + proc.Id + " port=" + s.MixedPort);
                return true;
            }
            catch (Exception ex)
            {
                Paths.Log("core start failed: " + ex.Message);
                return false;
            }
        }

        public void Stop()
        {
            try
            {
                if (proc != null && !proc.HasExited)
                {
                    proc.Kill();
                    proc.WaitForExit(5000);
                    Paths.Log("core stopped");
                }
            }
            catch (Exception ex) { Paths.Log("core stop failed: " + ex.Message); }
        }

        public bool WaitPort(int port, int timeoutMs)
        {
            DateTime end = DateTime.Now.AddMilliseconds(timeoutMs);
            while (DateTime.Now < end)
            {
                try
                {
                    using (TcpClient c = new TcpClient())
                    {
                        IAsyncResult ar = c.BeginConnect(IPAddress.Loopback, port, null, null);
                        if (ar.AsyncWaitHandle.WaitOne(500) && c.Connected) return true;
                    }
                }
                catch { }
                Thread.Sleep(300);
            }
            return false;
        }

        public string Api(string method, string path, string body)
        {
            using (WebClient wc = new WebClient())
            {
                wc.Proxy = null;
                wc.Encoding = Encoding.UTF8;
                wc.Headers["Authorization"] = "Bearer " + s.ControllerSecret;
                string url = "http://127.0.0.1:" + s.ControllerPort + path;
                if (method == "GET") return wc.DownloadString(url);
                wc.Headers["Content-Type"] = "application/json";
                return wc.UploadString(url, method, body == null ? "" : body);
            }
        }

        public List<Group> GetGroups()
        {
            List<Group> list = new List<Group>();
            string json = Api("GET", "/proxies", null);
            JavaScriptSerializer js = new JavaScriptSerializer();
            js.MaxJsonLength = 32 * 1024 * 1024;
            Dictionary<string, object> root = js.Deserialize<Dictionary<string, object>>(json);
            if (root == null || !root.ContainsKey("proxies")) return list;
            Dictionary<string, object> proxies = root["proxies"] as Dictionary<string, object>;
            if (proxies == null) return list;
            foreach (KeyValuePair<string, object> kv in proxies)
            {
                Dictionary<string, object> node = kv.Value as Dictionary<string, object>;
                if (node == null) continue;
                string type = node.ContainsKey("type") ? Convert.ToString(node["type"]) : "";
                if (type != "Selector" && type != "Fallback" && type != "URLTest" && type != "LoadBalance") continue;
                Group g = new Group();
                g.Name = kv.Key;
                g.Type = type;
                if (node.ContainsKey("now")) g.Now = Convert.ToString(node["now"]);
                if (node.ContainsKey("all"))
                {
                    System.Collections.IEnumerable arr = node["all"] as System.Collections.IEnumerable;
                    if (arr != null && !(arr is string))
                        foreach (object o in arr) g.All.Add(Convert.ToString(o));
                }
                list.Add(g);
            }
            list.Sort(delegate(Group a, Group b) { return string.Compare(a.Name, b.Name, StringComparison.Ordinal); });
            return list;
        }

        public void Select(string group, string node)
        {
            string body = "{\"name\":\"" + JsonEscape(node) + "\"}";
            Api("PUT", "/proxies/" + Uri.EscapeDataString(group), body);
        }

        public Dictionary<string, int> TestDelays(List<string> nodes, int timeoutMs)
        {
            Dictionary<string, int> result = new Dictionary<string, int>();
            if (nodes == null || nodes.Count == 0) return result;
            object gate = new object();
            int pending = nodes.Count;
            foreach (string raw in nodes)
            {
                string n = raw;
                ThreadPool.QueueUserWorkItem(delegate
                {
                    int ms = -1;
                    try
                    {
                        string path = "/proxies/" + Uri.EscapeDataString(n) + "/delay?timeout=" + timeoutMs
                            + "&url=" + Uri.EscapeDataString("https://www.gstatic.com/generate_204");
                        string json = Api("GET", path, null);
                        JavaScriptSerializer js = new JavaScriptSerializer();
                        Dictionary<string, object> d = js.Deserialize<Dictionary<string, object>>(json);
                        if (d != null && d.ContainsKey("delay")) ms = Convert.ToInt32(d["delay"]);
                    }
                    catch { ms = -1; }
                    lock (gate)
                    {
                        result[n] = ms;
                        pending--;
                        if (pending <= 0) Monitor.Pulse(gate);
                    }
                });
            }
            lock (gate)
            {
                while (pending > 0) if (!Monitor.Wait(gate, timeoutMs + 5000)) break;
                return new Dictionary<string, int>(result);
            }
        }

        private static string JsonEscape(string v)
        {
            return v.Replace("\\", "\\\\").Replace("\"", "\\\"");
        }
    }

    internal static class SystemProxy
    {
        private const string RegPath = @"Software\Microsoft\Windows\CurrentVersion\Internet Settings";

        [DllImport("wininet.dll", SetLastError = true)]
        private static extern bool InternetSetOption(IntPtr hInternet, int dwOption, IntPtr lpBuffer, int dwBufferLength);

        public static bool IsEnabled()
        {
            try
            {
                using (RegistryKey k = Registry.CurrentUser.OpenSubKey(RegPath))
                {
                    if (k == null) return false;
                    object v = k.GetValue("ProxyEnable");
                    return v != null && Convert.ToInt32(v) != 0;
                }
            }
            catch { return false; }
        }

        public static void Set(bool on, int port)
        {
            using (RegistryKey k = Registry.CurrentUser.OpenSubKey(RegPath, true))
            {
                if (k == null) throw new Exception("internet settings key missing");
                if (on)
                {
                    k.SetValue("ProxyEnable", 1, RegistryValueKind.DWord);
                    k.SetValue("ProxyServer", "127.0.0.1:" + port, RegistryValueKind.String);
                    k.SetValue("ProxyOverride", "<local>", RegistryValueKind.String);
                }
                else
                {
                    k.SetValue("ProxyEnable", 0, RegistryValueKind.DWord);
                }
            }
            InternetSetOption(IntPtr.Zero, 39, IntPtr.Zero, 0);
            InternetSetOption(IntPtr.Zero, 37, IntPtr.Zero, 0);
            Paths.Log("system proxy " + (on ? "on:" + port : "off"));
        }
    }

    internal static class Subscriptions
    {
        public static string Download(Settings s)
        {
            using (WebClient wc = new WebClient())
            {
                wc.Proxy = null;
                wc.Headers["User-Agent"] = s.SubscriptionUserAgent;
                byte[] data = wc.DownloadData(s.SubscriptionUrl);
                return Encoding.UTF8.GetString(data);
            }
        }

        public static bool ValidateConfig(Settings s, string cfgPath)
        {
            try
            {
                ProcessStartInfo psi = new ProcessStartInfo();
                psi.FileName = Paths.CoreExe;
                psi.Arguments = "-t -d \"" + Paths.DataDir + "\" -f \"" + cfgPath + "\"";
                psi.UseShellExecute = false;
                psi.CreateNoWindow = true;
                psi.RedirectStandardOutput = true;
                psi.RedirectStandardError = true;
                using (Process p = Process.Start(psi))
                {
                    string stdout = p.StandardOutput.ReadToEnd();
                    string stderr = p.StandardError.ReadToEnd();
                    p.WaitForExit(30000);
                    bool ok = p.HasExited && p.ExitCode == 0;
                    if (!ok) Paths.Log("config validate failed rc=" + (p.HasExited ? p.ExitCode : -1) + " out=" + stdout + " err=" + stderr);
                    return ok;
                }
            }
            catch (Exception ex)
            {
                Paths.Log("config validate error: " + ex.Message);
                return false;
            }
        }

        public static bool Update(Settings s, out string msg)
        {
            try
            {
                string raw = Download(s);
                if (raw == null || raw.IndexOf("proxies:", StringComparison.OrdinalIgnoreCase) < 0)
                {
                    msg = "订阅内容无效（缺少 proxies 段）";
                    return false;
                }
                string cfg = ConfigBuilder.Rebuild(raw, s);
                string tmp = Paths.ConfigFile + ".new";
                File.WriteAllText(tmp, cfg, new UTF8Encoding(false));
                if (!ValidateConfig(s, tmp))
                {
                    try { File.Delete(tmp); } catch { }
                    msg = "配置校验失败，旧配置保留";
                    return false;
                }
                File.WriteAllText(Paths.ProfileFile, raw, new UTF8Encoding(false));
                if (File.Exists(Paths.ConfigFile)) File.Copy(Paths.ConfigFile, Paths.ConfigFile + ".bak", true);
                File.Copy(tmp, Paths.ConfigFile, true);
                File.Delete(tmp);
                msg = "订阅已更新（" + new FileInfo(Paths.ConfigFile).Length + " 字节）";
                Paths.Log(msg);
                return true;
            }
            catch (Exception ex)
            {
                Paths.Log("subscription update error: " + ex.Message);
                msg = "更新失败：" + ex.Message;
                return false;
            }
        }
    }

    internal static class Commands
    {
        private static void Write(string text)
        {
            try { File.WriteAllText(Paths.CmdOut, text, new UTF8Encoding(false)); } catch { }
        }

        public static int UpdateSub()
        {
            Settings s = Settings.Load();
            string msg;
            bool ok = Subscriptions.Update(s, out msg);
            Write((ok ? "OK " : "FAIL ") + msg);
            return ok ? 0 : 1;
        }

        public static int Proxy(bool on)
        {
            try
            {
                Settings s = Settings.Load();
                SystemProxy.Set(on, s.MixedPort);
                Write("proxy_enable=" + (SystemProxy.IsEnabled() ? 1 : 0));
                return 0;
            }
            catch (Exception ex)
            {
                Write("EX " + ex.Message);
                return 1;
            }
        }
    }

    internal static class SelfTest
    {
        private static int HttpTest(int port)
        {
            try
            {
                HttpWebRequest req = (HttpWebRequest)WebRequest.Create("https://www.gstatic.com/generate_204");
                req.Proxy = new WebProxy("127.0.0.1", port);
                req.Timeout = 20000;
                req.ReadWriteTimeout = 20000;
                req.UserAgent = "ClashLite/1.0";
                using (HttpWebResponse resp = (HttpWebResponse)req.GetResponse())
                {
                    return (int)resp.StatusCode;
                }
            }
            catch (WebException ex)
            {
                HttpWebResponse r = ex.Response as HttpWebResponse;
                if (r != null) return (int)r.StatusCode;
                return -1;
            }
            catch { return -2; }
        }

        private static string SelectRoundTrip(Core core, List<Group> groups)
        {
            try
            {
                foreach (Group g in groups)
                {
                    if (g.Type != "Selector" || g.Name == "GLOBAL" || g.All.Count < 2 || string.IsNullOrEmpty(g.Now)) continue;
                    string target = null;
                    foreach (string n in g.All) { if (n != g.Now) { target = n; break; } }
                    if (target == null) continue;
                    core.Select(g.Name, target);
                    string now = null;
                    foreach (Group g2 in core.GetGroups()) if (g2.Name == g.Name) now = g2.Now;
                    bool ok = now == target;
                    try { core.Select(g.Name, g.Now); } catch { }
                    return (ok ? "OK" : "FAIL") + " group=" + g.Name + " from=" + g.Now + " to=" + target;
                }
                return "SKIP";
            }
            catch (Exception ex)
            {
                return "EX " + ex.Message;
            }
        }

        private static string DelayProbe(Core core, List<Group> groups)
        {
            try
            {
                Group target = null;
                foreach (Group g in groups) if (g.Type == "Selector" && g.Name.IndexOf("选择", StringComparison.Ordinal) >= 0 && g.All.Count > 1) { target = g; break; }
                if (target == null) foreach (Group g in groups) if (g.Type == "Selector" && g.Name != "GLOBAL" && g.All.Count > 1) { target = g; break; }
                if (target == null) return "SKIP";
                List<string> nodes = new List<string>();
                foreach (string n in target.All)
                {
                    if (n == "DIRECT" || n == "REJECT" || n == "PASS") continue;
                    nodes.Add(n);
                    if (nodes.Count >= 6) break;
                }
                Dictionary<string, int> d = core.TestDelays(nodes, 2000);
                int ok = 0;
                int min = int.MaxValue;
                foreach (KeyValuePair<string, int> kv in d)
                {
                    if (kv.Value >= 0) { ok++; if (kv.Value < min) min = kv.Value; }
                }
                return "group=" + target.Name + " tested=" + nodes.Count + " ok=" + ok + (ok > 0 ? (" min=" + min + "ms") : "");
            }
            catch (Exception ex) { return "EX " + ex.Message; }
        }

        public static int Run(int? mixedPortOverride)
        {
            StringBuilder sb = new StringBuilder();
            try
            {
                Settings s = Settings.Load();
                if (mixedPortOverride.HasValue && mixedPortOverride.Value > 0) s.MixedPort = mixedPortOverride.Value;
                sb.AppendLine("mixed_port=" + s.MixedPort);
                if (!File.Exists(Paths.ProfileFile))
                {
                    string raw = Subscriptions.Download(s);
                    File.WriteAllText(Paths.ProfileFile, raw, new UTF8Encoding(false));
                    sb.AppendLine("sub_downloaded=1");
                }
                else sb.AppendLine("sub_cached=1");
                string cfgPath = Paths.ConfigFile;
                string cfg;
                if (mixedPortOverride.HasValue && mixedPortOverride.Value > 0)
                {
                    cfg = ConfigBuilder.Rebuild(File.ReadAllText(Paths.ProfileFile, Encoding.UTF8), s);
                    cfgPath = Path.Combine(Paths.DataDir, "config.selftest.yaml");
                    File.WriteAllText(cfgPath, cfg, new UTF8Encoding(false));
                }
                else if (!File.Exists(Paths.ConfigFile))
                {
                    cfg = ConfigBuilder.Rebuild(File.ReadAllText(Paths.ProfileFile, Encoding.UTF8), s);
                    File.WriteAllText(Paths.ConfigFile, cfg, new UTF8Encoding(false));
                }
                Core core = new Core(s, cfgPath);
                sb.AppendLine("core_start=" + core.Start());
                bool ready = core.WaitPort(s.ControllerPort, 30000);
                sb.AppendLine("controller_ready=" + ready);
                int groups = 0;
                if (ready)
                {
                    string v = core.Api("GET", "/version", null);
                    sb.AppendLine("version=" + (v.Length > 200 ? v.Substring(0, 200) : v));
                    List<Group> gs = core.GetGroups();
                    groups = gs.Count;
                    sb.AppendLine("groups=" + groups);
                    if (gs.Count > 0) sb.AppendLine("first_group=" + gs[0].Name + " now=" + gs[0].Now);
                    sb.AppendLine("select_test=" + SelectRoundTrip(core, gs));
                    sb.AppendLine("delay_probe=" + DelayProbe(core, gs));
                }
                bool mixedReady = core.WaitPort(s.MixedPort, 15000);
                sb.AppendLine("mixed_port_ready=" + mixedReady);
                int code = HttpTest(s.MixedPort);
                sb.AppendLine("proxy_http=" + code);
                core.Stop();
                sb.AppendLine("core_stop=" + (core.Running ? 0 : 1));
                bool ok = ready && code == 204;
                sb.AppendLine(ok ? "SELFTEST_OK" : "SELFTEST_FAIL");
                File.WriteAllText(Paths.SelfTestOut, sb.ToString(), new UTF8Encoding(false));
                return ok ? 0 : 1;
            }
            catch (Exception ex)
            {
                sb.AppendLine("EX " + ex);
                try { File.WriteAllText(Paths.SelfTestOut, sb.ToString(), new UTF8Encoding(false)); } catch { }
                return 2;
            }
        }
    }

    internal class App : ApplicationContext
    {
        private readonly Settings cfg;
        private readonly Core core;
        private readonly NotifyIcon tray;
        private ContextMenuStrip menu;
        private readonly Control marshaller = new Control();
        private readonly System.Windows.Forms.Timer timer;
        private Point clickPos;
        private DateTime lastSubMenuClick = DateTime.MinValue;
        private List<Group> groups = new List<Group>();
        private Dictionary<string, int> delays = new Dictionary<string, int>();
        private volatile bool busy;
        private string busyText = "";
        private bool lastRunning;
        private bool menuOpen;
        private string pendingText;
        private string lastText;
        private string status = "";
        private ToolStripMenuItem statusItem;

        public App()
        {
            marshaller.CreateControl();
            cfg = Settings.Load();
            core = new Core(cfg);
            menu = new ContextMenuStrip();
            menu.Opening += OnMenuOpening;
            menu.Closed += OnMenuClosed;
            menu.Closing += OnMenuClosing;
            tray = new NotifyIcon();
            tray.Icon = LoadTrayIcon();
            tray.Visible = true;
            tray.ContextMenuStrip = menu;
            tray.MouseClick += delegate(object s, MouseEventArgs e)
            {
                if (e.Button != MouseButtons.Left) return;
                clickPos = Cursor.Position;
                ShowMenu();
            };
            tray.Text = "ClashLite";
            timer = new System.Windows.Forms.Timer();
            timer.Interval = 3000;
            timer.Tick += delegate { OnTimerTick(); };
            timer.Start();
            StartCore(true);
        }

        private static Icon LoadTrayIcon()
        {
            try
            {
                Icon ic = Icon.ExtractAssociatedIcon(Application.ExecutablePath);
                if (ic != null) return ic;
            }
            catch { }
            return SystemIcons.Application;
        }

        private void Post(Action a)
        {
            try
            {
                if (marshaller.IsHandleCreated) marshaller.BeginInvoke(a);
            }
            catch (Exception ex) { Paths.Log("Post failed: " + ex.Message); }
        }

        private void RunBackground(Action body)
        {
            ThreadPool.QueueUserWorkItem(delegate
            {
                try { body(); }
                catch (Exception ex)
                {
                    Paths.Log("background error: " + ex);
                    Post(delegate { busy = false; UpdateTrayText(); });
                }
            });
        }

        private void ShowMenu()
        {
            if (menu.Visible) return;
            try { menu.Show(clickPos); return; }
            catch (Exception ex) { Paths.Log("menu show failed: " + ex.Message + " -> recreate"); }
            try { menu.Dispose(); } catch { }
            menuOpen = false;
            menu = new ContextMenuStrip();
            menu.Opening += OnMenuOpening;
            menu.Closed += OnMenuClosed;
            menu.Closing += OnMenuClosing;
            tray.ContextMenuStrip = menu;
            try { menu.Show(clickPos); }
            catch (Exception ex) { Paths.Log("menu show retry failed: " + ex.Message); }
        }

        private void OnMenuClosed(object sender, ToolStripDropDownClosedEventArgs e)
        {
            menuOpen = false;
            statusItem = null;
            ApplyTrayText();
        }

        [DllImport("user32.dll")]
        private static extern bool SetForegroundWindow(IntPtr hWnd);

        private void OnMenuClosing(object sender, ToolStripDropDownClosingEventArgs e)
        {
            if (e.CloseReason == ToolStripDropDownCloseReason.ItemClicked) { e.Cancel = true; return; }
            // 焦点被任务栏/其他窗口抢走时，只要鼠标还在菜单上就夺回前台，
            // 否则菜单会留在屏幕上但无法操作；鼠标在菜单外则按正常逻辑关闭
            if (e.CloseReason == ToolStripDropDownCloseReason.AppFocusChange
                && (CursorInsideMenus() || DateTime.Now - lastSubMenuClick < TimeSpan.FromMilliseconds(400)))
            {
                e.Cancel = true;
                Paths.Log("menu closing: AppFocusChange stolen -> reactivate");
                Post(delegate { ReactivateMenu(); });
                return;
            }
            Paths.Log("menu closing: " + e.CloseReason);
        }

        private void OnSubMenuClosing(object sender, ToolStripDropDownClosingEventArgs e)
        {
            if (e.CloseReason != ToolStripDropDownCloseReason.ItemClicked) return;
            // 拦下框架的关闭，菜单链保持激活；随后只把该子菜单自己优雅收起并夺回前台
            e.Cancel = true;
            lastSubMenuClick = DateTime.Now;
            ToolStripDropDown dd = sender as ToolStripDropDown;
            if (dd == null) return;
            Post(delegate
            {
                try { dd.Close(ToolStripDropDownCloseReason.CloseCalled); } catch { }
                ReactivateMenu();
                RequestMenuRefresh();
            });
        }

        private bool refreshQueued;

        private void RequestMenuRefresh()
        {
            if (!menu.Visible || refreshQueued) return;
            refreshQueued = true;
            Post(delegate
            {
                refreshQueued = false;
                // 有子菜单展开时重建会把展开状态弄乱，等它们收起后的下一次刷新
                if (!menu.Visible || AnyDropDownOpen()) return;
                BuildMenuItems();
            });
        }

        private bool AnyDropDownOpen()
        {
            return DropDownListVisible(menu.Items);
        }

        private static bool DropDownListVisible(ToolStripItemCollection items)
        {
            foreach (ToolStripItem it in items)
            {
                ToolStripDropDownItem di = it as ToolStripDropDownItem;
                if (di == null || !di.HasDropDownItems) continue;
                if (di.DropDown.Visible) return true;
                if (DropDownListVisible(di.DropDown.Items)) return true;
            }
            return false;
        }

        private void ReactivateMenu()
        {
            if (!menu.Visible) return;
            bool ok = false;
            try { ok = SetForegroundWindow(menu.Handle); } catch { }
            if (ok) return;
            // 夺不回前台就干脆关掉，避免留下看得见却点不动的菜单
            Paths.Log("reactivate failed -> close menu");
            try { menu.Close(ToolStripDropDownCloseReason.CloseCalled); } catch { }
        }

        private bool CursorInsideMenus()
        {
            Point p = Cursor.Position;
            if (menu.Visible && menu.RectangleToScreen(menu.ClientRectangle).Contains(p)) return true;
            return DropDownListContains(menu.Items, p);
        }

        private static bool DropDownListContains(ToolStripItemCollection items, Point p)
        {
            foreach (ToolStripItem it in items)
            {
                ToolStripDropDownItem di = it as ToolStripDropDownItem;
                if (di == null || !di.HasDropDownItems) continue;
                ToolStripDropDown dd = di.DropDown;
                if (dd.Visible && dd.RectangleToScreen(dd.ClientRectangle).Contains(p)) return true;
                if (dd.Visible && DropDownListContains(dd.Items, p)) return true;
            }
            return false;
        }

        private void SetStatus(string text)
        {
            status = text;
            Post(delegate
            {
                if (statusItem != null && !statusItem.IsDisposed)
                {
                    statusItem.Text = text;
                    statusItem.Available = !string.IsNullOrEmpty(text);
                }
                UpdateTrayText();
            });
        }

        private bool ProxyPointsToUs()
        {
            try
            {
                using (RegistryKey k = Registry.CurrentUser.OpenSubKey(@"Software\Microsoft\Windows\CurrentVersion\Internet Settings"))
                {
                    if (k == null) return false;
                    object v = k.GetValue("ProxyServer");
                    string s = v == null ? "" : Convert.ToString(v);
                    return s == "127.0.0.1:" + cfg.MixedPort;
                }
            }
            catch { return false; }
        }

        private Group PrimaryGroup()
        {
            foreach (Group g in groups) if (g.Type == "Selector" && g.Name.IndexOf("选择", StringComparison.Ordinal) >= 0 && g.All.Count > 0) return g;
            foreach (Group g in groups) if (g.Type == "Selector" && g.Name != "GLOBAL" && g.All.Count > 1) return g;
            foreach (Group g in groups) if (g.Type == "Selector" && g.Name != "GLOBAL") return g;
            return null;
        }

        private string DelaySuffix(string node)
        {
            if (string.IsNullOrEmpty(node)) return "";
            int ms;
            if (!delays.TryGetValue(node, out ms)) return "";
            return ms < 0 ? "（超时）" : "（" + ms + "ms）";
        }

        private void OnTimerTick()
        {
            bool running = core.Running;
            if (lastRunning && !running && !busy)
            {
                groups = new List<Group>();
                if (SystemProxy.IsEnabled() && ProxyPointsToUs())
                {
                    try
                    {
                        SystemProxy.Set(false, cfg.MixedPort);
                        SetStatus("内核已退出，系统代理已同步关闭");
                    }
                    catch { }
                }
            }
            lastRunning = running;
            UpdateTrayText();
        }

        private void UpdateTrayText()
        {
            try
            {
                string text;
                if (busy) text = "ClashLite " + busyText;
                else if (!core.Running) text = "ClashLite 已停止";
                else
                {
                    Group g = PrimaryGroup();
                    text = "ClashLite 运行中 · " + cfg.MixedPort;
                    if (g != null && !string.IsNullOrEmpty(g.Now)) text = "ClashLite · " + g.Now;
                }
                if (text.Length > 63) text = text.Substring(0, 63);
                pendingText = text;
                if (menuOpen) { RequestMenuRefresh(); return; }
                ApplyTrayText();
            }
            catch { }
        }

        private void ApplyTrayText()
        {
            try
            {
                if (pendingText == null || pendingText == lastText) return;
                lastText = pendingText;
                tray.Text = pendingText;
            }
            catch { }
        }

        private void StartCore(bool notifySuccess)
        {
            if (busy) return;
            busy = true;
            busyText = "启动中…";
            UpdateTrayText();
            RunBackground(delegate
            {
                bool ok = core.Start();
                bool ready = ok && core.WaitPort(cfg.MixedPort, 20000) && core.WaitPort(cfg.ControllerPort, 10000);
                List<Group> gs = null;
                if (ready) { try { gs = core.GetGroups(); } catch { } }
                Post(delegate
                {
                    busy = false;
                    if (gs != null) groups = gs;
                    lastRunning = core.Running;
                    UpdateTrayText();
                    if (notifySuccess)
                    {
                        if (ready) SetStatus("内核已启动 → 127.0.0.1:" + cfg.MixedPort);
                        else SetStatus("内核启动失败：" + (core.Running ? "端口未就绪，详见日志" : "进程未起来，详见日志"));
                    }
                });
            });
        }

        private void StopCore(bool turnOffProxy, string reason)
        {
            if (busy) return;
            bool proxyOn = turnOffProxy && SystemProxy.IsEnabled() && ProxyPointsToUs();
            busy = true;
            busyText = "停止中…";
            UpdateTrayText();
            RunBackground(delegate
            {
                core.Stop();
                if (proxyOn)
                {
                    try { SystemProxy.Set(false, cfg.MixedPort); } catch { }
                }
                Post(delegate
                {
                    busy = false;
                    groups = new List<Group>();
                    lastRunning = false;
                    UpdateTrayText();
                    SetStatus(reason + (proxyOn ? "，系统代理已同步关闭" : ""));
                });
            });
        }

        private void RestartCore()
        {
            if (busy) return;
            busy = true;
            busyText = "重启中…";
            UpdateTrayText();
            RunBackground(delegate
            {
                core.Stop();
                Thread.Sleep(500);
                bool ok = core.Start();
                bool ready = ok && core.WaitPort(cfg.MixedPort, 20000) && core.WaitPort(cfg.ControllerPort, 10000);
                List<Group> gs = null;
                if (ready) { try { gs = core.GetGroups(); } catch { } }
                Post(delegate
                {
                    busy = false;
                    if (gs != null) groups = gs;
                    lastRunning = core.Running;
                    UpdateTrayText();
                    SetStatus(ready ? "内核已重启" : "重启失败，详见日志");
                });
            });
        }

        private void ToggleProxy()
        {
            if (busy) return;
            bool wasOn = SystemProxy.IsEnabled() && ProxyPointsToUs();
            if (wasOn)
            {
                try
                {
                    SystemProxy.Set(false, cfg.MixedPort);
                    SetStatus("系统代理已关闭");
                }
                catch (Exception ex) { SetStatus("切换失败：" + ex.Message); }
                return;
            }
            if (core.Running)
            {
                try
                {
                    SystemProxy.Set(true, cfg.MixedPort);
                    SetStatus("系统代理已开启 → 127.0.0.1:" + cfg.MixedPort);
                }
                catch (Exception ex) { SetStatus("切换失败：" + ex.Message); }
                return;
            }
            busy = true;
            busyText = "启动中…";
            UpdateTrayText();
            RunBackground(delegate
            {
                bool ok = core.Start();
                bool ready = ok && core.WaitPort(cfg.MixedPort, 20000);
                bool proxyOk = false;
                if (ready) { try { SystemProxy.Set(true, cfg.MixedPort); proxyOk = true; } catch { } }
                List<Group> gs = null;
                if (ready) { try { gs = core.GetGroups(); } catch { } }
                Post(delegate
                {
                    busy = false;
                    if (gs != null) groups = gs;
                    lastRunning = core.Running;
                    UpdateTrayText();
                    SetStatus(proxyOk ? "内核已启动，系统代理已开启 → 127.0.0.1:" + cfg.MixedPort : "无法开启系统代理：内核启动失败，详见日志");
                });
            });
        }

        private void RefreshGroupsAsync()
        {
            if (!core.Running) return;
            RunBackground(delegate
            {
                List<Group> gs = null;
                try { gs = core.GetGroups(); } catch (Exception ex) { Paths.Log("refresh groups failed: " + ex.Message); }
                if (gs == null) return;
                Post(delegate { groups = gs; UpdateTrayText(); });
            });
        }

        private void RunDelayTest(Group g, bool autoSelect)
        {
            if (busy || g == null || !core.Running) return;
            busy = true;
            busyText = "测速中…";
            UpdateTrayText();
            RunBackground(delegate
            {
                List<string> nodes = new List<string>();
                foreach (string n in g.All)
                {
                    if (n == "DIRECT" || n == "REJECT" || n == "PASS" || n == "COMPATIBLE") continue;
                    nodes.Add(n);
                }
                Dictionary<string, int> d;
                try { d = core.TestDelays(nodes, 2500); }
                catch (Exception ex) { Paths.Log("delay test failed: " + ex.Message); d = new Dictionary<string, int>(); }
                int ok = 0;
                string best = null;
                int bestMs = int.MaxValue;
                foreach (KeyValuePair<string, int> kv in d)
                {
                    if (kv.Value >= 0) { ok++; if (kv.Value < bestMs) { bestMs = kv.Value; best = kv.Key; } }
                }
                List<Group> gs = null;
                if (autoSelect && best != null)
                {
                    try { core.Select(g.Name, best); gs = core.GetGroups(); }
                    catch (Exception ex) { Paths.Log("auto select failed: " + ex.Message); best = null; }
                }
                string balloon;
                if (autoSelect) balloon = best != null ? "已选最快：" + best + "（" + bestMs + "ms）" : "测速完成：无可用节点，未切换";
                else balloon = "测速完成：" + ok + "/" + nodes.Count + " 可用" + (best != null ? "，最低 " + best + "（" + bestMs + "ms）" : "");
                Post(delegate
                {
                    foreach (KeyValuePair<string, int> kv in d) delays[kv.Key] = kv.Value;
                    busy = false;
                    if (gs != null) groups = gs;
                    lastRunning = core.Running;
                    UpdateTrayText();
                    SetStatus(balloon);
                });
            });
        }

        private void UpdateSubscription()
        {
            if (busy) return;
            busy = true;
            busyText = "更新订阅…";
            UpdateTrayText();
            RunBackground(delegate
            {
                string msg;
                bool wasRunning = core.Running;
                bool ok = Subscriptions.Update(cfg, out msg);
                if (ok && wasRunning)
                {
                    try
                    {
                        core.Api("PUT", "/configs?force=true", "{\"path\":\"" + JsonPath(Paths.ConfigFile) + "\"}");
                        core.WaitPort(cfg.ControllerPort, 10000);
                    }
                    catch (Exception ex)
                    {
                        Paths.Log("hot reload failed: " + ex.Message + " -> restart core");
                        core.Stop();
                        core.Start();
                        if (!core.WaitPort(cfg.ControllerPort, 20000)) msg += "（内核重启失败）";
                    }
                }
                List<Group> gs = null;
                if (ok && core.Running) { try { gs = core.GetGroups(); } catch { } }
                Post(delegate
                {
                    busy = false;
                    if (gs != null) groups = gs;
                    lastRunning = core.Running;
                    UpdateTrayText();
                    SetStatus(msg);
                });
            });
        }

        private static string JsonPath(string path)
        {
            return path.Replace("\\", "\\\\").Replace("\"", "\\\"");
        }

        private void OnMenuOpening(object sender, CancelEventArgs e)
        {
            menuOpen = true;
            BuildMenuItems();
        }

        private void BuildMenuItems()
        {
            menu.Items.Clear();
            string state = busy ? busyText : (core.Running ? "运行中 · 127.0.0.1:" + cfg.MixedPort : "已停止");
            ToolStripMenuItem head = new ToolStripMenuItem("ClashLite · " + state);
            head.Enabled = false;
            menu.Items.Add(head);
            statusItem = new ToolStripMenuItem(this.status);
            statusItem.Enabled = false;
            statusItem.Available = !string.IsNullOrEmpty(this.status);
            menu.Items.Add(statusItem);

            if (busy)
            {
                ToolStripMenuItem wait = new ToolStripMenuItem(busyText);
                wait.Enabled = false;
                menu.Items.Add(wait);
            }
            else if (core.Running)
            {
                ToolStripMenuItem stop = new ToolStripMenuItem("停止内核");
                stop.Click += delegate { StopCore(true, "内核已停止"); };
                menu.Items.Add(stop);
                ToolStripMenuItem restart = new ToolStripMenuItem("重启内核");
                restart.Click += delegate { RestartCore(); };
                menu.Items.Add(restart);
            }
            else
            {
                ToolStripMenuItem start = new ToolStripMenuItem("启动内核");
                start.Click += delegate { StartCore(true); };
                menu.Items.Add(start);
            }

            ToolStripMenuItem proxy = new ToolStripMenuItem("系统代理（127.0.0.1:" + cfg.MixedPort + "）");
            proxy.Checked = SystemProxy.IsEnabled() && ProxyPointsToUs();
            proxy.Enabled = !busy;
            proxy.Click += delegate { ToggleProxy(); };
            menu.Items.Add(proxy);

            menu.Items.Add(new ToolStripSeparator());

            Group primary = PrimaryGroup();
            ToolStripMenuItem nodeMenu = new ToolStripMenuItem(primary == null
                ? "节点：（未加载）"
                : "节点：" + primary.Name + " → " + (string.IsNullOrEmpty(primary.Now) ? "-" : primary.Now) + DelaySuffix(primary.Now));
            nodeMenu.Enabled = !busy;
            nodeMenu.DropDown.Closing += OnSubMenuClosing;
            if (primary == null)
            {
                ToolStripMenuItem na = new ToolStripMenuItem(core.Running ? "（暂无数据，右键菜单可刷新）" : "（内核未运行）");
                na.Enabled = false;
                nodeMenu.DropDownItems.Add(na);
            }
            else
            {
                if (primary.Type == "Selector")
                {
                    Group pg = primary;
                    ToolStripMenuItem test = new ToolStripMenuItem("测速（不切换节点）");
                    test.Enabled = core.Running && !busy;
                    test.Click += delegate { RunDelayTest(pg, false); };
                    nodeMenu.DropDownItems.Add(test);
                    ToolStripMenuItem fastest = new ToolStripMenuItem("测速并选最快");
                    fastest.Enabled = core.Running && !busy;
                    fastest.Click += delegate { RunDelayTest(pg, true); };
                    nodeMenu.DropDownItems.Add(fastest);
                    nodeMenu.DropDownItems.Add(new ToolStripSeparator());
                }
                AddNodeItems(nodeMenu, primary);
            }
            menu.Items.Add(nodeMenu);

            ToolStripMenuItem others = BuildOtherGroupsMenu(primary);
            if (others != null) menu.Items.Add(others);

            menu.Items.Add(new ToolStripSeparator());

            ToolStripMenuItem update = new ToolStripMenuItem("更新订阅");
            update.Enabled = !busy;
            update.Click += delegate { UpdateSubscription(); };
            menu.Items.Add(update);

            ToolStripMenuItem openDir = new ToolStripMenuItem("打开数据目录");
            openDir.Click += delegate { try { Process.Start("explorer.exe", Paths.DataDir); } catch { } };
            menu.Items.Add(openDir);

            ToolStripMenuItem openLog = new ToolStripMenuItem("查看日志");
            openLog.Click += delegate { try { Process.Start("notepad.exe", Paths.LogFile); } catch { } };
            menu.Items.Add(openLog);

            menu.Items.Add(new ToolStripSeparator());

            ToolStripMenuItem exit = new ToolStripMenuItem("退出");
            exit.Click += delegate
            {
                timer.Stop();
                tray.Visible = false;
                core.Stop();
                if (SystemProxy.IsEnabled() && ProxyPointsToUs())
                {
                    try { SystemProxy.Set(false, cfg.MixedPort); } catch { }
                }
                tray.Dispose();
                marshaller.Dispose();
                ExitThread();
            };
            menu.Items.Add(exit);
        }

        private void AddNodeItems(ToolStripMenuItem parent, Group g)
        {
            if (!core.Running)
            {
                ToolStripMenuItem na = new ToolStripMenuItem("（内核未运行）");
                na.Enabled = false;
                parent.DropDownItems.Add(na);
                return;
            }
            if (g.All.Count == 0)
            {
                ToolStripMenuItem na = new ToolStripMenuItem("（无节点）");
                na.Enabled = false;
                parent.DropDownItems.Add(na);
                return;
            }
            int limit = Math.Min(g.All.Count, 80);
            for (int i = 0; i < limit; i++)
            {
                string node = g.All[i];
                ToolStripMenuItem nm = new ToolStripMenuItem(node + DelaySuffix(node));
                nm.Checked = (node == g.Now);
                string groupName = g.Name;
                nm.Click += delegate
                {
                    RunBackground(delegate
                    {
                        try
                        {
                            core.Select(groupName, node);
                            Paths.Log("select " + groupName + " -> " + node);
                            List<Group> gs = core.GetGroups();
                            Post(delegate { groups = gs; SetStatus("已切换 → " + node); UpdateTrayText(); });
                        }
                        catch (Exception ex)
                        {
                            Paths.Log("select failed: " + ex.Message);
                            SetStatus("切换失败：" + ex.Message);
                        }
                    });
                };
                parent.DropDownItems.Add(nm);
            }
            if (g.All.Count > limit)
            {
                ToolStripMenuItem more = new ToolStripMenuItem("… 共 " + g.All.Count + " 个");
                more.Enabled = false;
                parent.DropDownItems.Add(more);
            }
        }

        private ToolStripMenuItem BuildOtherGroupsMenu(Group primary)
        {
            List<Group> others = new List<Group>();
            foreach (Group g in groups) if (primary == null || g.Name != primary.Name) others.Add(g);
            if (others.Count == 0) return null;
            ToolStripMenuItem root = new ToolStripMenuItem("其他策略组");
            root.DropDown.Closing += OnSubMenuClosing;
            foreach (Group g in others)
            {
                bool selectable = g.Type == "Selector";
                ToolStripMenuItem gm = new ToolStripMenuItem(g.Name + " → " + (g.Now == null ? "-" : g.Now) + (selectable ? "" : "（自动）"));
                if (!selectable)
                {
                    gm.Enabled = false;
                    root.DropDownItems.Add(gm);
                    continue;
                }
                Group gg = g;
                gm.DropDown.Closing += OnSubMenuClosing;
                ToolStripMenuItem test = new ToolStripMenuItem("测速");
                test.Enabled = core.Running && !busy;
                test.Click += delegate { RunDelayTest(gg, false); };
                gm.DropDownItems.Add(test);
                gm.DropDownItems.Add(new ToolStripSeparator());
                AddNodeItems(gm, g);
                root.DropDownItems.Add(gm);
            }
            return root;
        }
    }

    internal static class Program
    {
        [STAThread]
        private static void Main(string[] args)
        {
            ServicePointManager.SecurityProtocol = (SecurityProtocolType)3072;
            ServicePointManager.DefaultConnectionLimit = 64;
            string mode = args.Length > 0 ? args[0].ToLowerInvariant() : "";
            if (mode == "--selftest")
            {
                int? port = null;
                if (args.Length > 1)
                {
                    int p;
                    if (int.TryParse(args[1], out p)) port = p;
                }
                Environment.Exit(SelfTest.Run(port));
            }
            if (mode == "--update-sub") Environment.Exit(Commands.UpdateSub());
            if (mode == "--proxy-on") Environment.Exit(Commands.Proxy(true));
            if (mode == "--proxy-off") Environment.Exit(Commands.Proxy(false));

            bool created;
            using (Mutex m = new Mutex(true, "ClashLiteSingleInstance", out created))
            {
                if (!created) return;
                Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException);
                Application.ThreadException += delegate(object s, ThreadExceptionEventArgs e) { Paths.Log("UI exception: " + e.Exception); };
                AppDomain.CurrentDomain.UnhandledException += delegate(object s, UnhandledExceptionEventArgs e) { Paths.Log("fatal: " + e.ExceptionObject); };
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Application.Run(new App());
            }
        }
    }
}
