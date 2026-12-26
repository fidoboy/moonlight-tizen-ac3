using System;
using System.Globalization;
using System.Runtime.InteropServices;

namespace MoonlightWmpHost
{
    // Best-effort read-only bridge to Samsung TV audio controls. Every library
    // and symbol is optional; no setter or playback API is called.
    internal static class TvAudioNativeDiagnostics
    {
        private const int RTLD_NOW = 2;

        [DllImport("libdl.so.2", CharSet = CharSet.Ansi)]
        private static extern IntPtr dlopen(string fileName, int flags);

        [DllImport("libdl.so.2", CharSet = CharSet.Ansi)]
        private static extern IntPtr dlsym(IntPtr handle, string symbol);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int GetIntDelegate(out int value);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int CheckAudioFormatDelegate(int format);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int GetEarcDriverStateDelegate(int port, out int state);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int IsArcReceiverConnectedDelegate();

        [UnmanagedFunctionPointer(CallingConvention.Cdecl, CharSet = CharSet.Ansi)]
        private delegate int GetCustomBoolDelegate(
            [MarshalAs(UnmanagedType.LPStr)] string key, out byte value);

        private static readonly object Gate = new object();
        private static IntPtr _avocHandle = IntPtr.Zero;
        private static IntPtr _hdmiControlHandle = IntPtr.Zero;
        private static IntPtr _soundManagerHandle = IntPtr.Zero;
        private static IntPtr _systemInfoHandle = IntPtr.Zero;
        private static IntPtr _hdmiCecHandle = IntPtr.Zero;

        private static IntPtr OpenLibrary(ref IntPtr handle, string path)
        {
            lock (Gate)
            {
                if (handle != IntPtr.Zero) return handle;
                try { handle = dlopen(path, RTLD_NOW); }
                catch { handle = IntPtr.Zero; }
                return handle;
            }
        }

        private static T Resolve<T>(IntPtr handle, string symbol) where T : class
        {
            if (handle == IntPtr.Zero) return null;
            try
            {
                IntPtr address = dlsym(handle, symbol);
                if (address == IntPtr.Zero) return null;
                return (T)(object)Marshal.GetDelegateForFunctionPointer(address, typeof(T));
            }
            catch { return null; }
        }

        private static bool TryGetAvocAudioFormat(out int value)
        {
            value = -1;
            IntPtr handle = OpenLibrary(ref _avocHandle, "/usr/lib/libavoc.so");
            GetIntDelegate getter = Resolve<GetIntDelegate>(handle, "avoc_get_audio_format");
            if (getter == null) return false;
            try
            {
                int status = getter(out value);
                return status == 0 && (value == 3 || value == 7 || value == 8);
            }
            catch { value = -1; return false; }
        }

        private static bool TryCheckPassThrough(out int supported)
        {
            supported = -1;
            IntPtr handle = OpenLibrary(ref _avocHandle, "/usr/lib/libavoc.so");
            CheckAudioFormatDelegate check = Resolve<CheckAudioFormatDelegate>(handle, "avoc_check_audio_format");
            if (check == null) return false;
            try
            {
                supported = check(7);
                return supported == 0 || supported == 1;
            }
            catch { supported = -1; return false; }
        }

        private static bool TryGetAvocEarcEnabled(out int enabled)
        {
            enabled = -1;
            IntPtr handle = OpenLibrary(ref _avocHandle, "/usr/lib/libavoc.so");
            GetIntDelegate getter = Resolve<GetIntDelegate>(handle, "avoc_get_earc_enable");
            if (getter == null) return false;
            try
            {
                int status = getter(out enabled);
                return status == 0 && (enabled == 0 || enabled == 1);
            }
            catch { enabled = -1; return false; }
        }

        private static bool TryGetEarcLinkState(out int active)
        {
            active = -1;
            // The secure wrapper issues the HDMI-switch driver's eARC-state
            // query. Firmware analysis maps its returned byte to a boolean
            // operability predicate (not the raw 0-7 NDP extra-info enum).
            IntPtr handle = OpenLibrary(ref _hdmiControlHandle, "/usr/lib/libhdmi-control.so.0.1");
            GetEarcDriverStateDelegate getter =
                Resolve<GetEarcDriverStateDelegate>(handle, "secvideo_hdmisw_getEARCDriverState");
            if (getter == null) return false;
            try
            {
                // The public wrapper accepts a one-based HDMI port. In the
                // audited firmware the kernel handler resolves this to its fixed
                // internal port 0, so this is a global driver-state observation.
                int status = getter(1, out active);
                return status == 0 && (active == 0 || active == 1);
            }
            catch { active = -1; return false; }
        }

        private static bool TryGetArcReceiverConnected(out int connected)
        {
            connected = -1;
            IntPtr handle = OpenLibrary(ref _hdmiCecHandle,
                "/usr/lib/libhdmicec-api.so.0.18.18");
            IsArcReceiverConnectedDelegate getter =
                Resolve<IsArcReceiverConnectedDelegate>(handle, "cec_is_receiver_connected_in_arc_port");
            if (getter == null) return false;
            try
            {
                int result = getter();
                if (result != 0 && result != 1) return false;
                connected = result;
                return true;
            }
            catch { connected = -1; return false; }
        }

        private static bool TryGetSpeakerSelection(out int selection)
        {
            selection = -1;
            IntPtr handle = OpenLibrary(ref _soundManagerHandle,
                "/usr/lib/libcapi-media-sound-manager-tv.so.0.1.3");
            GetIntDelegate getter = Resolve<GetIntDelegate>(handle, "sound_manager_get_speaker_selection");
            if (getter == null) return false;
            try
            {
                int status = getter(out selection);
                return status == 0 && selection >= 0 && selection <= 32;
            }
            catch { selection = -1; return false; }
        }

        private static bool TryGetFmsBool(string key, out int value)
        {
            value = -1;
            IntPtr handle = OpenLibrary(ref _systemInfoHandle,
                "/usr/lib/libcapi-system-info.so.0.2.1");
            GetCustomBoolDelegate getter = Resolve<GetCustomBoolDelegate>(handle, "system_info_get_custom_bool");
            if (getter == null) return false;
            try
            {
                byte raw;
                int status = getter(key, out raw);
                if (status != 0 || raw > 1) return false;
                value = raw;
                return true;
            }
            catch { value = -1; return false; }
        }

        private static string NumberOrNull(bool available, int value)
        {
            return available ? value.ToString(CultureInfo.InvariantCulture) : "null";
        }

        private static string BoolOrNull(bool available, int value)
        {
            return available ? (value == 0 ? "false" : "true") : "null";
        }

        public static string QueryJson(int expectedChannels)
        {
            int audioFormat, passThroughAvailable, earcEnabled, earcActive, arcReceiverConnected, speakerSelection;
            int sidAudioOutOptical, sidOptical, sidAudioOut;
            bool hasAudioFormat, hasPassThrough = false, hasEarcEnabled, hasEarcActive, hasArcReceiverConnected, hasSpeakerSelection;
            bool hasSidAudioOutOptical, hasSidOptical, hasSidAudioOut;

            lock (Gate)
            {
                // AVOC is the first native source. If it independently proves
                // PCM for a multichannel session, do not probe the other sources.
                hasAudioFormat = TryGetAvocAudioFormat(out audioFormat);
                passThroughAvailable = -1;
                if (expectedChannels >= 6 && hasAudioFormat && audioFormat == 3)
                {
                    hasEarcEnabled = false;
                    hasEarcActive = false;
                    hasArcReceiverConnected = false;
                    hasSpeakerSelection = false;
                    hasSidAudioOutOptical = false;
                    hasSidOptical = false;
                    hasSidAudioOut = false;
                    earcEnabled = earcActive = arcReceiverConnected = speakerSelection = -1;
                    sidAudioOutOptical = sidOptical = sidAudioOut = -1;
                }
                else
                {
                    hasPassThrough = TryCheckPassThrough(out passThroughAvailable);

                    if (expectedChannels >= 6 && hasAudioFormat && audioFormat == 7 &&
                        hasPassThrough && passThroughAvailable == 0)
                    {
                        hasEarcEnabled = false;
                        hasEarcActive = false;
                        hasArcReceiverConnected = false;
                        hasSpeakerSelection = false;
                        hasSidAudioOutOptical = false;
                        hasSidOptical = false;
                        hasSidAudioOut = false;
                        earcEnabled = earcActive = arcReceiverConnected = speakerSelection = -1;
                        sidAudioOutOptical = sidOptical = sidAudioOut = -1;
                    }
                    else
                    {
                        hasEarcEnabled = TryGetAvocEarcEnabled(out earcEnabled);
                        hasEarcActive = TryGetEarcLinkState(out earcActive);
                        hasArcReceiverConnected = TryGetArcReceiverConnected(out arcReceiverConnected);
                        hasSpeakerSelection = TryGetSpeakerSelection(out speakerSelection);
                        hasSidAudioOutOptical = TryGetFmsBool("TV_SID_AUDIO_OUT_OPTICAL", out sidAudioOutOptical);
                        hasSidOptical = TryGetFmsBool("TV_SID_OPTICAL", out sidOptical);
                        hasSidAudioOut = TryGetFmsBool("TV_SID_AUDIO_OUT", out sidAudioOut);
                    }
                }
            }

            return "{"
                + "\"avocAudioFormat\":" + NumberOrNull(hasAudioFormat, audioFormat) + ","
                + "\"passThroughAvailable\":" + BoolOrNull(hasPassThrough, passThroughAvailable) + ","
                + "\"avocEarcEnabled\":" + BoolOrNull(hasEarcEnabled, earcEnabled) + ","
                + "\"earcLinkActive\":" + BoolOrNull(hasEarcActive, earcActive) + ","
                + "\"arcReceiverConnected\":" + BoolOrNull(hasArcReceiverConnected, arcReceiverConnected) + ","
                + "\"speakerSelection\":" + NumberOrNull(hasSpeakerSelection, speakerSelection) + ","
                + "\"tvSidAudioOutOptical\":" + BoolOrNull(hasSidAudioOutOptical, sidAudioOutOptical) + ","
                + "\"tvSidOptical\":" + BoolOrNull(hasSidOptical, sidOptical) + ","
                + "\"tvSidAudioOut\":" + BoolOrNull(hasSidAudioOut, sidAudioOut) + ","
                // SpeakerSelection and optical feature keys are returned raw. The
                // route enum is model/firmware-specific; do not infer optical selection
                // until its value mapping is validated on the target TV.
                + "\"opticalOutputSelected\":null"
                + "}";
        }
    }
}
