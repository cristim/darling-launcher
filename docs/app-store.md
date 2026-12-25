# App Store

**App Store…** (beside the search of the available apps) finds apps in the App Store, adds free ones to your Apple account, downloads them and installs them into the selected prefix. It is off until a prefix is selected.

**The launcher starts no App Store app today.** iPad apps can be installed but not started, and Mac apps are not downloaded. [Why](#what-can-run) is below.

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
2. Search, and select an app.
3. **Get and install** is offered for free apps, **Install** for apps the account already owns. Otherwise the window says why not.

Each **Get** asks first, because it adds the app to your account, accepts any new App Store terms, and declares the age check done. After you confirm, and right before the app is added, the launcher looks it up again. It gets nothing when:

- the app is not free, or its price is unknown or has changed;
- your list of apps could not be read completely, so it is not known whether you own it;
- there is not enough disk space (6 GB must stay free). If the store gives no size, this may only show during the download.

If a later step fails, the app stays in your account.

Paid apps are never bought here. If you cancel while an app is being added to your account, whether Apple finished that is unknown; choose **Check again** to read the list anew.

The launcher asks before it stops a running prefix, which ends everything in it. Until the install ends, imports, launches and prefix changes are refused.

The download goes to a private folder beside the prefix and is deleted afterwards, because the `.ipa` contains your e-mail address. After a crash the folder is removed the next time the launcher starts, once it is 24 hours old, if the launcher still knows a prefix beside it. The unpacked files of an interrupted install go the same way. The installed app keeps the licence file that ipatool adds; whether that identifies your account has not been checked.

The log holds the kind and result of each ipatool call and the stage an install ended at, never your account. Double-clicking a blocked app logs its name.

## What can run

| Class of app | Search | Install | Start |
|---|---|---|---|
| iPad (`.ipa`) | yes | yes | no |
| Mac (`.pkg`) | yes | no | no |

iPhone-only apps are not searched for.

**iPad apps** are blocked for two separate reasons:

- **FairPlay.** Apps from the App Store are normally encrypted. This has not yet been checked on a real download. The launcher reads only the header of the app's executable. If it carries an encryption command with a non-zero `cryptid`, the code is unreadable without Apple's keys. The launcher does not decrypt it or work around the licence check, and will not.
- **Platform.** Even without encryption, these are iOS programs. They expect the iOS version of UIKit and its services, which Darling does not provide. Not tried.

The launcher records the reason in the prefix's catalog (`blocked`) when it installs the app, before the app gets its final name. The app list, the recovery window, the fix agent, the run engine and the MCP server all refuse to start a blocked app. Double-click the app to see its reason.

**Mac apps** come as a package that ipatool decrypts itself while downloading, by running Apple's own store component in an emulator; it has no option to leave that out. The launcher therefore downloads no Mac apps. Whether they would start in Darling has not been tested.
