using System.Diagnostics;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using Apps2Samsung.Certificate;

namespace MoonlightTizenInstaller.Core.Certificates;

/// <summary>
/// Mirrors a usable Moonlight signing profile into the per-user Apps2Samsung certificate store.
/// Apps2Samsung needs the author/distributor PKCS#12 files and password.txt; device-profile.xml
/// is also used by its permit-install path on older TVs. Moonlight's CSR and signed-response
/// artefacts are not copied.
/// </summary>
public static class Apps2SamsungCertificateSync
{
    public static Apps2SamsungCertificateSyncResult Sync(CertificateProfile profile)
    {
        ArgumentNullException.ThrowIfNull(profile);

        var appData = Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData);
        if (string.IsNullOrWhiteSpace(appData))
            return new(Apps2SamsungCertificateSyncState.NotDetected);

        // Apps2Samsung stores user data in %APPDATA%\Apps2Samsung on Windows and
        // ~/.config/Apps2Samsung on macOS/Linux. Also check standard install locations so a
        // newly installed app can receive the profile before its first launch.
        var appDataDirectory = Path.Combine(appData, "Apps2Samsung");
        if (!IsInstalled(appDataDirectory))
            return new(Apps2SamsungCertificateSyncState.NotDetected);

        try
        {
            Directory.CreateDirectory(appDataDirectory);
            var sourceDirectory = Path.GetFullPath(profile.ProfileDir);
            var sourceAuthor = Path.Combine(sourceDirectory, "author.p12");
            var sourceDistributor = Path.Combine(sourceDirectory, "distributor.p12");
            if (!File.Exists(sourceAuthor) || !File.Exists(sourceDistributor))
                throw new FileNotFoundException("The Moonlight signing profile is incomplete.");

            var sourceThumbprint = ReadThumbprint(sourceAuthor, profile.Password);
            var certificateRoot = Path.Combine(appDataDirectory, "Certificate");
            var destination = Path.Combine(certificateRoot, profile.ProfileName);
            var destinationPassword = Path.Combine(destination, "password.txt");
            var sourceDeviceProfile = Path.Combine(sourceDirectory, "device-profile.xml");
            var destinationDeviceProfile = Path.Combine(destination, "device-profile.xml");

            var sourceDistributorThumbprint = ReadThumbprint(sourceDistributor, profile.Password);
            var deviceProfileMatches = !File.Exists(sourceDeviceProfile) ||
                                       FilesEqual(sourceDeviceProfile, destinationDeviceProfile);
            if (File.Exists(Path.Combine(destination, "author.p12")) &&
                File.Exists(Path.Combine(destination, "distributor.p12")) &&
                File.Exists(destinationPassword) &&
                deviceProfileMatches)
            {
                try
                {
                    var existingPassword = File.ReadAllText(destinationPassword).Trim();
                    if (!string.IsNullOrEmpty(existingPassword) &&
                        string.Equals(
                            sourceThumbprint,
                            ReadThumbprint(Path.Combine(destination, "author.p12"), existingPassword),
                            StringComparison.OrdinalIgnoreCase) &&
                        string.Equals(
                            sourceDistributorThumbprint,
                            ReadThumbprint(Path.Combine(destination, "distributor.p12"), existingPassword),
                            StringComparison.OrdinalIgnoreCase))
                        return new(Apps2SamsungCertificateSyncState.AlreadyCurrent);
                }
                catch
                {
                    // An unreadable or incomplete Apps2Samsung profile is replaced below.
                }
            }

            Directory.CreateDirectory(certificateRoot);
            var staging = Path.Combine(certificateRoot, $".{profile.ProfileName}.sync-{Guid.NewGuid():N}");
            var backup = Path.Combine(certificateRoot, $".{profile.ProfileName}.backup-{Guid.NewGuid():N}");
            var movedExisting = false;
            try
            {
                Directory.CreateDirectory(staging);
                // Apps2Samsung discovers the profile through author.p12, loads both PKCS#12
                // files with password.txt, and uses device-profile.xml for permit-install on
                // older TVs. The CSR and signed-response artefacts are not needed by the app.
                File.Copy(sourceAuthor, Path.Combine(staging, "author.p12"));
                File.Copy(sourceDistributor, Path.Combine(staging, "distributor.p12"));
                var deviceProfile = Path.Combine(sourceDirectory, "device-profile.xml");
                if (File.Exists(deviceProfile))
                    File.Copy(deviceProfile, Path.Combine(staging, "device-profile.xml"));

                // Apps2Samsung' certificate loader expects a plaintext password.txt in the
                // profile directory; the Moonlight installer keeps this secret in the OS vault.
                var passwordFile = Path.Combine(staging, "password.txt");
                File.WriteAllText(
                    passwordFile,
                    profile.Password,
                    new UTF8Encoding(encoderShouldEmitUTF8Identifier: false));
                if (!OperatingSystem.IsWindows())
                {
                    try
                    {
                        File.SetUnixFileMode(passwordFile, UnixFileMode.UserRead | UnixFileMode.UserWrite);
                    }
                    catch
                    {
                        // The app-data directory is already user-scoped; file-mode hardening is best effort.
                    }
                }

                // Validate both PKCS#12 files before touching the existing Apps2Samsung profile.
                _ = ReadThumbprint(Path.Combine(staging, "author.p12"), profile.Password);
                _ = ReadThumbprint(Path.Combine(staging, "distributor.p12"), profile.Password);

                if (Directory.Exists(destination))
                {
                    Directory.Move(destination, backup);
                    movedExisting = true;
                }

                Directory.Move(staging, destination);
                if (movedExisting)
                    Directory.Delete(backup, recursive: true);

                return new(Apps2SamsungCertificateSyncState.Synchronized);
            }
            catch
            {
                if (Directory.Exists(destination) && movedExisting)
                    Directory.Delete(destination, recursive: true);
                if (movedExisting && Directory.Exists(backup) && !Directory.Exists(destination))
                    Directory.Move(backup, destination);
                throw;
            }
            finally
            {
                if (Directory.Exists(staging))
                    Directory.Delete(staging, recursive: true);
                if (Directory.Exists(backup))
                    Directory.Delete(backup, recursive: true);
            }
        }
        catch (Exception ex)
        {
            Trace.WriteLine($"[Apps2Samsung] Moonlight certificate synchronization failed: {ex}");
            return new(Apps2SamsungCertificateSyncState.Failed, ex.Message);
        }
    }

    private static bool IsInstalled(string appDataDirectory)
    {
        if (Directory.Exists(appDataDirectory))
            return true;

        if (OperatingSystem.IsWindows())
        {
            var candidates = new[]
            {
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "Apps2Samsung", "Apps2Samsung.exe"),
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86), "Apps2Samsung", "Apps2Samsung.exe"),
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Programs", "Apps2Samsung", "Apps2Samsung.exe")
            };
            return candidates.Any(File.Exists) || IsOnPath("Apps2Samsung.exe");
        }

        if (OperatingSystem.IsMacOS())
        {
            var candidates = new[]
            {
                "/Applications/Apps2Samsung.app/Contents/MacOS/Apps2Samsung",
                Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile),
                    "Applications", "Apps2Samsung.app", "Contents", "MacOS", "Apps2Samsung")
            };
            return candidates.Any(File.Exists) || IsOnPath("Apps2Samsung");
        }

        if (OperatingSystem.IsLinux())
        {
            var candidates = new[]
            {
                "/opt/apps2samsung/Apps2Samsung",
                "/usr/bin/Apps2Samsung",
                "/usr/local/bin/Apps2Samsung"
            };
            return candidates.Any(File.Exists) || IsOnPath("Apps2Samsung");
        }

        return false;
    }

    private static bool IsOnPath(string executableName)
    {
        var path = Environment.GetEnvironmentVariable("PATH");
        if (string.IsNullOrWhiteSpace(path))
            return false;

        return path.Split(Path.PathSeparator, StringSplitOptions.RemoveEmptyEntries)
            .Any(directory => File.Exists(Path.Combine(directory, executableName)));
    }

    private static bool FilesEqual(string first, string second)
    {
        try
        {
            return File.Exists(first) &&
                   File.Exists(second) &&
                   File.ReadAllBytes(first).AsSpan().SequenceEqual(File.ReadAllBytes(second));
        }
        catch
        {
            return false;
        }
    }

    private static string ReadThumbprint(string path, string password)
    {
#pragma warning disable SYSLIB0057
        using var certificate = new X509Certificate2(
            path, password, X509KeyStorageFlags.EphemeralKeySet);
#pragma warning restore SYSLIB0057
        return certificate.Thumbprint
            ?? throw new InvalidOperationException($"Could not read the certificate thumbprint from '{path}'.");
    }
}

public enum Apps2SamsungCertificateSyncState
{
    NotDetected,
    AlreadyCurrent,
    Synchronized,
    Failed
}

public sealed record Apps2SamsungCertificateSyncResult(
    Apps2SamsungCertificateSyncState State,
    string? Error = null);
