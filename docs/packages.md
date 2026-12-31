# Packages: signatures, catalogues and upgrades

[apps.md](apps.md) says what an app is. This page is about how one gets on the
machine: who made it, where it comes from, what else it needs, and how it is
replaced without ever being half there.

```
app available               what the catalogues have
app install testtool        from a catalogue, with what it needs
app install ./notes.app     from a file
app upgrade                 everything that is newer
app info notes              what it is, what it may do, and who signed it
```

*Applications* does the same with a window: Catalogue, and Updates.

## Signatures

A package (`NAME.app`) is still a tar archive of one folder. Behind it come a
signature and a trailer of 24 bytes (`struct appsign_trailer` in `user/lib/system/appsign.h`).
`tar` stops at the archive's end, so it does not notice them. The signature is
RSA-3072 with SHA-256, over the archive and the trailer. The kernel's `kernel/security/crypto/rsa.c`
checks it, as it does for [modules](modules.md).

The machine trusts whoever has a public key in `/etc/app-keys/NAME.pub`, where only root can put
one. NAME is what people see: "Signed by inos". Delete the file, and nothing with that key can be installed any more.

| The package is | `app install` |
| --- | --- |
| signed with a trusted key | installs it |
| not signed, or signed with a key that is not here | refuses, unless `--unsigned` is given. In a window: asks, with a warning |
| changed after it was signed | always refuses |

- An installed app remembers its key (`.signer` in its folder). **An update has to have the same
  key.** So neither a stranger nor another catalogue can replace an app.
- A folder cannot be signed: installing one needs `--unsigned`.
- The package is copied first, and only the copy is checked and unpacked. Its owner cannot change it in between.
- A signature says who made an app, not that it is harmless. Its permissions limit what it can do.

## Catalogues

`/etc/app-sources` says where apps come from, one place a line:

```
inos = /packages
games = https://example.com/inos
```

A place is a folder, or an `https://` or `http://` address. It has packages, and a file `index` that lists them.
The key for both is `/etc/app-keys/NAME.pub`, with the name from the line. It does not matter that `http` can be
read and changed on the way: what was changed does not fit its signature.

The index is text, signed like a package (but one cannot pass for the other):

```
serial = 1798471721
expires = 2027-06-30

package = testtool.app
app = testtool
size = 45678
sha256 = 41b0...
id = org.inos.test.testtool
version = 2.0
needs = org.inos.test.testbase 1.10, inos 1.0
```

`serial` rises with each new index. inos keeps the last one, in `/apps/.sources` (or `~/.apps/.sources`), and refuses
one with a lower number: somebody who sends an old index, which is signed too, would hide an update. `expires` may be
left out. After that day nothing is installed from the index, so nobody can hold an update back for ever.

`app install`, `app upgrade` and `app available` fetch the indexes first; `app refresh` does only that. If a place cannot
be reached, the last index counts. If two places have the same app, the first line does.

### Making one

```
tools/make_keys.sh mykeys apps                              # mykeys/apps.key: keep it to yourself
tools/app_repository.py public mykeys/apps.key > games.pub  # for /etc/app-keys
tools/app_repository.py sign mykeys/apps.key game.app site/game.app
tools/app_repository.py index mykeys/apps.key site --expires 2027-06-30
```

Then any web server can serve `site/`. `make` does this for `/packages`, with `keys/apps.key`, which it
makes the first time and which is not in git. `make KEYS=DIR` takes another folder. The apps that come with inos count as
signed with it, so its catalogue can update them.

## What an app needs

A line of the manifest:

```
needs = org.inos.base 1.2, org.inos.other, inos 1.1
```

Ids of other apps, each with the lowest version that will do, or none if any will. `inos` is the
system itself, by the version of its [ABI](abi.md). `app install` brings what is missing from the catalogues, and that brings what it
needs. If something is nowhere to be found, nothing is installed. `app remove` refuses while another app needs this one. What
is in `/apps` cannot rely on what a user installed only for themselves.

**Versions** are compared piece by piece, and numbers as numbers: 1.9 is older than 1.10. Of two that begin the same,
the longer one is newer: 1.0, 1.0-beta, 1.0.1. An older version is never put over a newer one: remove that first.

## All or nothing

`app install`, `upgrade` and `remove` make one change, however many apps are in it. It happens completely or
not at all, also when the power fails. `user/commands/app/change.c` does it, in `/apps/.change`:

1. Every new app is fetched, checked and unpacked in `new/`. Until here nothing has changed: whatever goes wrong, the folder is deleted.
2. `sync`, so that they are on the disk. Then the file `plan` gets its name, and `sync` again. From here on the change counts.
3. The old apps are renamed into `old/`, and the new ones into their places.
4. `.change` is renamed to `.old-1`: done.

If it is cut off after step 2, the next `app recover` does the renames that are left. The service `apps` runs it at each start, before the desktop,
`/etc/startup` runs it for a user's own apps, and so does any other change. If a rename fails, `plan` becomes `undo`, and the same steps lead back.

**Apps that run** while they are replaced go on with their old files: a program is read from the disk as it runs, and
ext2 gives a deleted file's blocks to others at once. So `.old-N` stays until the machine has been started again, and
the next change or start after that deletes it. Until then an upgrade takes the room of both versions. Start the app again to get the new one.

Only one change at a time is made in `/apps`, and one for each user. Another one waits for up to 10 seconds.

## Not there yet

- Keys cannot be revoked from afar, or replaced by a new one that the old one signed: root changes the file.
- A user's own apps are finished at the next login or change, not at the start of the machine.
- What is installed is not checked again later: whoever is root can change files in `/apps`.

## Tests

- `run packagetest` (self-test): packages with one byte changed, strangers' and unsigned ones; catalogues that are
  old, out of date, changed, or from a web server; what apps need; and a change cut off after each of its steps.
- `make upgradecrashtest` (about 30 s): cuts the power at 40 moments of an upgrade of two apps, and starts inos from what is left.
- `tests/hwtest.py`, app manager: Updates, with root's password.
