# MNtfs 0.1.7

- Fixed **Could not install NTFS name support … Operation not permitted** on macOS 27. MNtfs now opens the macOS Installer to add this component. Enter your administrator password there, and choose **Allow** if macOS asks whether Installer may make the change.
- **Erase** no longer uses an administrator shell that macOS 27 blocks from drives, even after MNtfs was given Full Disk Access. macOS now checks the permission of MNtfs itself. If MNtfs still reports that access was not allowed, turn it on in **System Settings → Privacy & Security → Full Disk Access**, then quit and reopen it.
- **Erase** checks the selected drive again after you enter the password, while holding it open, so a drive that was swapped in the meantime is not formatted. The formatter no longer runs as root.

Name support is optional and only changes the name shown in Finder and Disk Utility. If it is already installed, you do not need to install it again.

Safely eject NTFS drives before installing this update.
