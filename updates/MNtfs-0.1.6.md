# MNtfs 0.1.6

**Back up important files before connecting an NTFS drive.** MNtfs now enables writing automatically, without asking, when the NTFS dirty flag is the only warning. Writing to an inconsistent file system can cause data loss. The flag stays set and the volume is still due for a check in Windows.

- The drive window and Diagnostics show a warning while writing is enabled on a dirty volume. MNtfs checks the volume again before enabling writes. A read-only request or an additional warning alongside the dirty flag still blocks writing.
- Unmounted drives show **Not mounted**. Unavailable capacity figures appear as dashes. A failed mount now includes the error code and next steps.
- **Verify** on an unmounted NTFS drive checks the dirty flag, hibernation state and NTFS journal without changing the drive. If macOS denies access, **Copy Command** provides a read-only check for an administrator to run in Terminal.
- As in 0.1.5, when Fast Startup or hibernation is the only issue, a writable mount can reset the open journal and remove the hibernation image. Resume Windows and shut it down fully before connecting the drive to preserve the saved session.

Safely eject NTFS drives before installing this update.
