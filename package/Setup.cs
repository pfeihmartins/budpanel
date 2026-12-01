using System;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Text;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Markup;
using System.Windows.Media.Imaging;
using Microsoft.Win32;
using Forms = System.Windows.Forms;

[assembly: AssemblyFileVersion("2.3.0.0")]
[assembly: AssemblyInformationalVersion("2.3.0")]
[assembly: AssemblyProduct("BudPanel")]
internal sealed class Setup
{
    const string RegistryPath = @"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\QCYDesktop";
    static readonly string SystemFolder = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "QCY MeloBuds");
    readonly Window window;
    bool busy, complete;

    [STAThread]
    static int Main()
    {
        var setup = new Setup();
        setup.window.ShowDialog();
        return setup.complete ? 0 : 1602;
    }

    T Field<T>(string name) where T : FrameworkElement { return (T)window.FindName(name); }

    Setup()
    {
        var assembly = Assembly.GetExecutingAssembly();
        using (var markup = assembly.GetManifestResourceStream("setup.xaml"))
            window = (Window)XamlReader.Load(markup);
        using (var stream = assembly.GetManifestResourceStream("app.ico")) {
            var image = BitmapFrame.Create(stream, BitmapCreateOptions.None, BitmapCacheOption.OnLoad);
            window.Icon = image;
            Field<Image>("AppIcon").Source = image;
        }
        var folder = Field<TextBox>("Folder");
        using (var key = Registry.LocalMachine.OpenSubKey(RegistryPath))
            folder.Text = key == null ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "BudPanel") : Convert.ToString(key.GetValue("InstallLocation", SystemFolder));
        Field<Button>("Browse").Click += delegate {
            using (var picker = new Forms.FolderBrowserDialog { SelectedPath = folder.Text, Description = "Escolha a pasta de instalação" })
                if (picker.ShowDialog() == Forms.DialogResult.OK) folder.Text = picker.SelectedPath;
        };
        Field<Button>("NextButton").Click += Next;
        Field<Button>("Cancel").Click += delegate { window.Close(); };
        window.Closing += delegate(object sender, System.ComponentModel.CancelEventArgs e) { e.Cancel = busy; };
    }

    void Visible(string name, bool show)
    {
        Field<FrameworkElement>(name).Visibility = show ? Visibility.Visible : Visibility.Collapsed;
    }

    async void Next(object sender, RoutedEventArgs e)
    {
        if (busy) return;
        var folder = Field<TextBox>("Folder");
        if (complete) {
            if (Field<CheckBox>("Launch").IsChecked == true) {
                try { Process.Start(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "explorer.exe"), "\"" + Path.Combine(folder.Text, "qcytray.exe") + "\""); }
                catch (Exception ex) { MessageBox.Show(window, ex.Message, window.Title); }
            }
            window.Close();
            return;
        }
        string path;
        try { path = Destination(); }
        catch (Exception ex) { MessageBox.Show(window, ex.Message, window.Title); return; }
        folder.Text = path;
        bool menu = Field<CheckBox>("MenuShortcut").IsChecked == true;
        bool desktop = Field<CheckBox>("DesktopShortcut").IsChecked == true;
        busy = true;
        Visible("Options", false);
        Visible("Status", true);
        Visible("Progress", true);
        Visible("NextButton", false);
        Visible("Cancel", false);
        var heading = Field<TextBlock>("Heading");
        var hint = Field<TextBlock>("Hint");
        var diagnostics = Field<Expander>("Diagnostics");
        diagnostics.IsExpanded = false;
        Field<TextBox>("Details").Clear();
        heading.Text = "Instalando o BudPanel";
        hint.Text = "Preparando os arquivos…";
        try {
            await Task.Run(() => Install(path, menu, desktop));
            complete = true;
            heading.Text = "Instalação concluída";
            hint.Text = path;
            Visible("Launch", true);
            Field<Button>("NextButton").Content = "Concluir";
        }
        catch (Exception ex) {
            heading.Text = "Instalação interrompida";
            hint.Text = ex.Message;
            diagnostics.IsExpanded = true;
            Visible("Cancel", true);
            Field<Button>("NextButton").Content = "Tentar novamente";
        }
        finally {
            busy = false;
            Visible("Progress", false);
            Visible("NextButton", true);
        }
    }

    void Report(object sender, DataReceivedEventArgs args)
    {
        string line = args.Data;
        if (String.IsNullOrWhiteSpace(line)) return;
        window.Dispatcher.Invoke((Action)delegate {
            if (line.StartsWith("==> ")) Field<TextBlock>("Hint").Text = line.Substring(4);
            var details = Field<TextBox>("Details");
            details.AppendText(line.Trim() + Environment.NewLine);
            details.ScrollToEnd();
        });
    }
    string Destination()
    {
        string raw = Field<TextBox>("Folder").Text.Trim();
        if (raw.Length < 3 || raw[1] != ':' || raw[2] != '\\')
            throw new IOException("Informe o caminho completo de uma pasta em um disco local.");
        string path = Path.GetFullPath(raw).TrimEnd('\\');
        if (path.Length < 3 || new DriveInfo(Path.GetPathRoot(path)).DriveType != DriveType.Fixed)
            throw new IOException("Escolha uma pasta em um disco local.");
        if (!String.Equals(path, SystemFolder, StringComparison.OrdinalIgnoreCase) && Directory.Exists(path)) {
            foreach (string entry in Directory.EnumerateFileSystemEntries(path))
                if (!String.Equals(entry, path + @"\qcytray.exe", StringComparison.OrdinalIgnoreCase) ||
                    !String.Equals(path, Convert.ToString(Registry.GetValue(@"HKEY_LOCAL_MACHINE\" + RegistryPath, "InstallLocation", "")), StringComparison.OrdinalIgnoreCase))
                    throw new IOException("Escolha uma pasta vazia ou crie uma subpasta para o BudPanel.");
        }
        return path;
    }

    void Install(string destination, bool menu, bool desktop)
    {
        string staging = Path.Combine(Path.GetDirectoryName(SystemFolder), "BudPanel-Setup-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(staging);
        try {
            using (Stream payload = Assembly.GetExecutingAssembly().GetManifestResourceStream("payload.zip"))
            using (var archive = new ZipArchive(payload, ZipArchiveMode.Read))
                archive.ExtractToDirectory(staging);
            var start = new ProcessStartInfo(Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe"));
            start.Arguments = "-NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false); & '.\\Install.ps1' -NoStart -PanelDirectory $env:QCY_PANEL_DIRECTORY\"";
            start.WorkingDirectory = staging;
            start.EnvironmentVariables["QCY_PANEL_DIRECTORY"] = destination;
            start.EnvironmentVariables["QCY_MENU_SHORTCUT"] = menu ? "1" : "0";
            start.EnvironmentVariables["QCY_DESKTOP_SHORTCUT"] = desktop ? "1" : "0";
            start.UseShellExecute = false;
            start.CreateNoWindow = true;
            start.RedirectStandardOutput = start.RedirectStandardError = true;
            start.StandardOutputEncoding = start.StandardErrorEncoding = Encoding.UTF8;
            using (var process = new Process { StartInfo = start }) {
                process.OutputDataReceived += Report;
                process.ErrorDataReceived += Report;
                process.Start();
                process.BeginOutputReadLine();
                process.BeginErrorReadLine();
                process.WaitForExit();
                if (process.ExitCode != 0) throw new IOException("Confira os detalhes da instalação abaixo.");
            }
        }
        finally { Directory.Delete(staging, true); }
    }
}
