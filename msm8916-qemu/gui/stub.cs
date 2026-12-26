// The two Windows programs: they find Python and run the app or its setup.
// Compiled by build_setup.py; SETUP has all files inside.
using System;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Windows.Forms;
using Microsoft.Win32;

[assembly: AssemblyTitle("Xiaomi Redmi 2 (emulated)")]
[assembly: AssemblyProduct("Xiaomi Redmi 2 (emulated)")]

static class Stub
{
    static string FindPython(string here)
    {
        string note = Path.Combine(here, "python.txt"), best = null;
        if (File.Exists(note)) {
            string path = File.ReadAllText(note).Trim();
            if (File.Exists(path))
                return path;
        }
        Version newest = new Version(3, 8);     // What the app needs, or more
        foreach (RegistryKey root in new[] { Registry.CurrentUser,
                                             Registry.LocalMachine })
            using (RegistryKey all = root.OpenSubKey(
                       @"Software\Python\PythonCore")) {
                if (all == null)
                    continue;
                foreach (string name in all.GetSubKeyNames())
                    using (RegistryKey key = all.OpenSubKey(
                               name + @"\InstallPath")) {
                        Version v;
                        string path = key == null ? null :
                            key.GetValue("WindowedExecutablePath") as string;
                        if (path != null && File.Exists(path) &&
                            Version.TryParse(name.Split('-')[0], out v) &&
                            v > newest) {
                            newest = v;
                            best = path;
                        }
                    }
            }
        return best;
    }

    static string Quote(string s)
    {
        return "\"" + s.TrimEnd('\\') + "\"";
    }

    [STAThread]
    static int Main(string[] args)
    {
        string here = AppDomain.CurrentDomain.BaseDirectory, script;
        string python = FindPython(here), temp = null;
        if (python == null) {
            if (MessageBox.Show(
                    "This needs Python, which is not on this computer yet. " +
                    "Open its download page?\n\nInstall it, then start this " +
                    "program again.", "Xiaomi Redmi 2",
                    MessageBoxButtons.YesNo, MessageBoxIcon.Information) ==
                DialogResult.Yes)
                Process.Start("https://www.python.org/downloads/windows/");
            return 1;
        }
        try {
#if SETUP
            temp = Path.Combine(Path.GetTempPath(),
                                "Redmi2Setup-" + Guid.NewGuid());
            Assembly me = Assembly.GetExecutingAssembly();
            foreach (string name in me.GetManifestResourceNames()) {
                string path = Path.Combine(temp, name.Replace('/', '\\'));
                Directory.CreateDirectory(Path.GetDirectoryName(path));
                using (Stream from = me.GetManifestResourceStream(name))
                using (FileStream to = File.Create(path))
                    from.CopyTo(to);
            }
            script = Path.Combine(temp, @"gui\setup.pyw");
#else
            script = Path.Combine(here, @"gui\phone_app.pyw");
#endif
            string line = Quote(script);
            foreach (string arg in args)
                line += " " + Quote(arg);
            ProcessStartInfo info = new ProcessStartInfo(python, line);
            info.UseShellExecute = false;
            info.WorkingDirectory = temp ?? here;
            using (Process p = Process.Start(info)) {
                if (temp == null)
                    return 0;
                p.WaitForExit();
                return p.ExitCode;
            }
        } catch (Exception e) {
            MessageBox.Show(e.Message, "Xiaomi Redmi 2",
                            MessageBoxButtons.OK, MessageBoxIcon.Error);
            return 1;
        } finally {
            try {
                if (temp != null)
                    Directory.Delete(temp, true);
            } catch (IOException) {
            } catch (UnauthorizedAccessException) {
            }
        }
    }
}
