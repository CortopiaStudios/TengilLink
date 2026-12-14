// TengilLink in the Unity editor: makes play mode use the TengilLink OpenXR runtime on this machine.
//
// Off by default; Tools > TengilLink > Use for Play Mode turns it on (an EditorPrefs value, per user and machine).
// When on, the files in Bin~ are copied to %LOCALAPPDATA%\TengilLink\bin\<version>, so a package update never
// has to replace a DLL the editor still holds, and the editor's environment points OpenXR at that copy.
// The runtime starts tlserver.exe from the same folder; the server wakes the headset, installs or updates
// the headset app and starts it, using the adb that ships with this Unity version.
using System;
using System.Diagnostics;
using System.IO;
using UnityEditor;
using UnityEngine;
using Debug = UnityEngine.Debug;

namespace Cortopia.TengilLink.Editor
{
    [InitializeOnLoad]
    static class TengilLink
    {
        const string PackageName = "com.cortopia.tengillink";
        const string EnabledPref = "TengilLink.Enabled";
        const string MenuUse = "Tools/TengilLink/Use for Play Mode";

        // Read by Unity's OpenXR runtime selector ("Other" entry, selected entry) and by the OpenXR loader.
        const string OtherRuntimeEnv = "OTHER_XR_RUNTIME_JSON";
        const string SelectedRuntimeEnv = "XR_SELECTED_RUNTIME_JSON";
        const string RuntimeEnv = "XR_RUNTIME_JSON";
        const string AdbEnv = "TL_ADB";
        const string DevEnv = "TL_DEV";  // set by TengilLink's tools\unity.ps1: a dev build is in use, leave it alone

        static string s_runtimeJson;

        static TengilLink()
        {
            Apply();
            EditorApplication.playModeStateChanged += OnPlayModeChanged;
            EditorApplication.delayCall += () => Menu.SetChecked(MenuUse, Enabled);
        }

        static bool Enabled
        {
            get => EditorPrefs.GetBool(EnabledPref, false);
            set => EditorPrefs.SetBool(EnabledPref, value);
        }

        static string DataFolder => Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "TengilLink");

        [MenuItem(MenuUse, priority = 0)]
        static void ToggleUse()
        {
            Enabled = !Enabled;
            Menu.SetChecked(MenuUse, Enabled);
            Apply();
            Debug.Log(Enabled
                ? "TengilLink: play mode now uses TengilLink. Plug in the headset and press Play."
                : "TengilLink: off. Play mode uses the system's OpenXR runtime again.");
        }

        [MenuItem(MenuUse, true)]
        static bool ToggleUseValidate()
        {
            Menu.SetChecked(MenuUse, Enabled);
            return Application.platform == RuntimePlatform.WindowsEditor;
        }

        [MenuItem("Tools/TengilLink/Open Logs Folder", priority = 20)]
        static void OpenLogs()
        {
            Directory.CreateDirectory(DataFolder);
            EditorUtility.RevealInFinder(Path.Combine(DataFolder, "server.log"));
        }

        [MenuItem("Tools/TengilLink/Edit Settings", priority = 21)]
        static void EditSettings()
        {
            string config = Path.Combine(DataFolder, "config.txt");
            if (!File.Exists(config))
            {
                EditorUtility.DisplayDialog("TengilLink", "config.txt is written the first time the TengilLink server starts. Press Play once with TengilLink turned on.", "OK");
                return;
            }
            Process.Start(new ProcessStartInfo(config) { UseShellExecute = true });
        }

        static void OnPlayModeChanged(PlayModeStateChange state)
        {
            // Unity's runtime selector clears XR_RUNTIME_JSON when play mode ends, but only hooks Play once its
            // settings page has been drawn. Setting it again here makes every Play use TengilLink either way.
            if (state == PlayModeStateChange.ExitingEditMode) Apply();
        }

        static void Apply()
        {
            if (Application.platform != RuntimePlatform.WindowsEditor) return;
            if (!string.IsNullOrEmpty(Environment.GetEnvironmentVariable(DevEnv))) return;

            if (!Enabled)
            {
                ClearIfOurs(OtherRuntimeEnv);
                ClearIfOurs(SelectedRuntimeEnv);
                ClearIfOurs(RuntimeEnv);
                return;
            }
            if (s_runtimeJson == null || !File.Exists(s_runtimeJson)) s_runtimeJson = InstallBinaries();
            if (s_runtimeJson == null) return;
            Environment.SetEnvironmentVariable(OtherRuntimeEnv, s_runtimeJson);
            Environment.SetEnvironmentVariable(SelectedRuntimeEnv, s_runtimeJson);
            Environment.SetEnvironmentVariable(RuntimeEnv, s_runtimeJson);
            string adb = Path.Combine(EditorApplication.applicationContentsPath, "PlaybackEngines", "AndroidPlayer", "SDK", "platform-tools", "adb.exe");
            if (File.Exists(adb)) Environment.SetEnvironmentVariable(AdbEnv, adb);
            else Debug.LogWarning("TengilLink: no adb in this Unity install (add the Android Build Support module). The headset will not be woken or updated; set adb= in TengilLink's config.txt to use another adb.");
        }

        static void ClearIfOurs(string name)
        {
            string value = Environment.GetEnvironmentVariable(name);
            if (!string.IsNullOrEmpty(value) && value.StartsWith(Path.Combine(DataFolder, "bin"), StringComparison.OrdinalIgnoreCase))
                Environment.SetEnvironmentVariable(name, null);
        }

        // Copies Bin~ to %LOCALAPPDATA%\TengilLink\bin\<version> unless it is there already, removes older
        // copies nothing holds open, and returns the path of tlrt.json (null if the package has no binaries).
        static string InstallBinaries()
        {
            var package = UnityEditor.PackageManager.PackageInfo.FindForAssembly(typeof(TengilLink).Assembly);
            if (package == null || package.name != PackageName)
            {
                Debug.LogError("TengilLink: package folder not found.");
                return null;
            }
            string source = Path.Combine(package.resolvedPath, "Bin~");
            string[] files = { "tlrt.dll", "tlrt.json", "tlserver.exe", "tengillink.apk" };
            foreach (string f in files)
            {
                if (File.Exists(Path.Combine(source, f))) continue;
                Debug.LogError($"TengilLink: {f} is missing from {source}. The package release is incomplete.");
                return null;
            }

            string bin = Path.Combine(DataFolder, "bin");
            string target = Path.Combine(bin, package.version);
            try
            {
                if (!File.Exists(Path.Combine(target, "tlrt.json")))
                {
                    Directory.CreateDirectory(target);
                    foreach (string f in files)
                        if (f != "tlrt.json") File.Copy(Path.Combine(source, f), Path.Combine(target, f), true);
                    File.Copy(Path.Combine(source, "tlrt.json"), Path.Combine(target, "tlrt.json"), true);  // last: marks the copy complete
                }
            }
            catch (Exception e)
            {
                Debug.LogError($"TengilLink: could not copy the runtime to {target}: {e.Message}");
                return null;
            }

            foreach (string old in Directory.GetDirectories(bin))
            {
                if (string.Equals(old, target, StringComparison.OrdinalIgnoreCase)) continue;
                try { Directory.Delete(old, true); }
                catch (Exception) { }  // still loaded by this editor or a running server: removed next time
            }
            return Path.Combine(target, "tlrt.json");
        }
    }
}
