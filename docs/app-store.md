# App Store

**App Store…** (beside the prefix selector) finds apps in the App Store, adds free ones to your Apple account, downloads them and installs them into the selected prefix. It is off until a prefix is selected.

**Mac apps can be started, but may not run in Darling; iPhone and iPad apps can be installed but not started.** [Why](#what-can-run) is below.

## Signing in

The launcher uses [ipatool](https://github.com/majd/ipatool), a separate program (MIT license), for everything that needs your account. **Fetch ipatool** downloads one fixed version from its GitHub releases into the launcher's data folder and refuses a file whose SHA-256 is not the expected one. Searching needs no account and no ipatool; it uses Apple's public iTunes Search API.

**Sign in** opens a terminal that runs `ipatool auth login`. You type your Apple ID, password and two-factor code there; the launcher never sees them. Then choose **Check again**.

Know this before you sign in:

- ipatool runs Apple components in an emulator and presents itself to Apple as a Mac. Apple does not offer this access, and it may put your account at risk.
- ipatool keeps your password in the desktop keyring. Without a working keyring (Secret Service) the launcher does not open the terminal, because ipatool would fall back to a file.
- Use only your own account.
- ipatool also keeps the session cookies of your account in `~/.ipatool/cookies`.

To sign out, run `ipatool auth revoke` with the ipatool in `tools/` of the launcher's data folder, which removes the account from the keyring. It leaves the cookies file; delete that yourself.

## Getting an app

1. Set the two-letter store country to that of your account. Prices and offers depend on it.
2. Choose iPad, iPhone or Mac, search, and select an app.
3. **Get and install** is offered for free apps, **Install** for apps the account already owns. Otherwise the window says why not.

Each **Get** asks first, because it adds the app to your account, accepts any new App Store terms, and declares the age check done. After you confirm, and right before the app is added, the launcher looks it up again. It gets nothing when:

- the app is not free, or its price is unknown or has changed;
- your lists of iPad, iPhone and Mac apps could not all be read completely, so it is not known whether you own it;
- there is not enough disk space (6 GB must stay free). If the store gives no size, this may only show during the download.

If a later step fails, the app stays in your account.

Paid apps are never bought here. If you cancel while an app is being added to your account, whether Apple finished that is unknown; choose **Check again** to read the list anew.

The launcher asks before it stops a running prefix, which ends everything in it. Until the install ends, imports, launches and prefix changes are refused.

The download goes to a private folder beside the prefix and is deleted afterwards, because an `.ipa` contains your e-mail address. After a crash the folder is removed the next time the launcher starts, once it is 24 hours old, if the launcher still knows a prefix beside it. The unpacked files of an interrupted install go the same way. The installed app keeps the licence file that ipatool adds; whether that identifies your account has not been checked.

The log holds the kind and result of each ipatool call and the stage an install ended at, never your account. Double-clicking a blocked app logs its name. So does an app that quits with code 173.

## What can run

| Class of app | Search | Install | Start |
|---|---|---|---|
| iPhone and iPad (`.ipa`) | yes | yes | no |
| Mac (`.pkg`) | yes | yes | allowed, but the app may not run |

Apps for Apple Watch and Apple TV are not searched for.

**iPhone and iPad apps** are blocked for two separate reasons:

- **FairPlay.** Apps from the App Store are normally encrypted. This has not yet been checked on a real download. The launcher reads only the header of the app's executable. If it carries an encryption command with a non-zero `cryptid`, the code is unreadable without Apple's keys. The launcher does not decrypt it or work around the licence check, and will not.
- **Platform.** Even without encryption, these are iOS programs. They expect the iOS version of UIKit and its services, which Darling does not provide. Not tried.

The launcher records the reason in the prefix's catalog (`blocked`) when it installs the app, before the app gets its final name. The app list, the recovery window, the fix agent, the run engine and the MCP server all refuse to start a blocked app. Double-click the app to see its reason.

**Mac apps** come as an encrypted installer package. ipatool decrypts it while downloading, by running Apple's own store component in an emulator; the launcher itself decrypts nothing. It then takes the app out of the package and never runs the package's scripts. A package that also installs files outside the app is refused, after the app was added to your account. No App Store app has been started in Darling this way yet, so expect some not to run:

- **No App Store receipt.** A Mac adds a receipt to an app from the App Store when it is installed; ipatool does not deliver one. An app that checks for it quits, by convention with exit code 173. The launcher then says so. It does not count that as a failure to repair, and it does not add a receipt or work around the check. When such an app fails in another way, a fix agent is told the same.
- **Darling itself.** Like any other Mac app, it may need something that Darling does not have yet.
- **Blocked after all.** A Mac app whose executable is still encrypted, cannot be read, has no code for this computer's processor, or is made for iPhone, iPad or another system than the Mac (an app for iPad can come as a Mac package) is installed but not started.

A Mac search lists apps made for the Mac, and the Mac versions of apps for iPad and Mac, without a size: the store gives only that of the iPad version. The licence is one, so an app you own for the iPad is owned for the Mac too. The sign used to find these Mac versions is not documented by Apple, and a wrong guess ends in an error after the app was added to your account.
