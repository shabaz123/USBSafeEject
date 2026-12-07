# USB Safe Eject for Windows 11

Ever been in a situation where something is preventing Windows from performing a safe eject?

I have, and got fed up enough to get AI assistance to create an app to solve this.

Either build the app (Visual Studio 2026) or click here to download and run the the pre-built installer:

[USB Safe Eject Installer download](https://github.com/shabaz123/USBSafeEject/releases/download/R1.0.0/UsbSafeEjectSetup.exe)

Note: You will likely get a warning from the web browser when you install, that it is an unknown application. If you don't trust it (understandable), please inspect the source code and build the app locally.

After the app installs, using it is a simple three-step process.

(1) Run the app. Press Refresh if required.

(2) Select the USB drive from the presented list.

(3) Click the button to perform the eject.

<img src="safe-eject-screenshot.png" width="60%">

If the drive cannot be ejected for some reason, then the app tries to discover the cause, and requests the user to close the identified applications which may be blocking eject. The user is presented with options if the application cannot be closed for any reason.

