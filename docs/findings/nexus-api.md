# Nexus Mods API

How the v3 API behaves when `../_shared/nexus/nexus_release.py` publishes through it. `../_shared/nexus/README.md`
says how to run the tool. All results below are Verified on 2026-11-30 against test mod 4639 (unpublished), unless
marked otherwise; they don't depend on the game build.

## IDs

| What                             | Proper Horse Controls | Test mod         |
| -------------------------------- | --------------------- | ---------------- |
| Site mod ID (URL)                | 4121                  | 4639             |
| Global mod ID (v3 calls)         | `38521561681945`      | `38521561682463` |
| File ID (`nexus.json` `file_id`) | `8332491`             | `8493153`        |

`GET /games/crimsondesert/mods/{site id}` gives the global ID, and `GET /team-mods` lists every mod on the account.

## Publishing a version

- **Old version:** with `archive_existing_file: false`, the version it replaces moves to category `old_version`
  (the Files tab's Old files) and the file's archived count stays 0.
- **Page version:** `update_mod_version: true` sets the mod page's version to the new one.
- **Last Updated:** v3 `updated_at` and v1 `updated_time` both changed to the upload's time. A forum report says
  `createModFile` doesn't refresh it, but adding a version to an existing file does. How the browse pages show it
  wasn't checked.
- **Version name:** the version takes the `name` sent; the file keeps its own name. PHC's versions up to 1.4.1 are all
  named `ProperHorseControls`, so from the next release the name changes to `Proper Horse Controls X.Y.Z`.
- **Upload:** a single-part upload with `md5` was `available` at the first poll. `md5` is required from 2026-12-01.
- **Security scan:** a new version shows `unverified` straight after upload, against `cleared` for older ones.

## Changelog

`POST /mods/{id}/changelogs` splits the text into one entry per line, and the page shows each as a bullet. PHC's
changelog entries on Nexus already match the line counts in `mod_page/changelog.txt`. The call only appends, so the
tool skips a version that already has entries.

## Description

`PATCH /mods/{id}` stores the BBCode as sent, with `<br />` after each newline and `<` `>` escaped. It keeps blank
lines after `[/list]` and leading indentation, which the site editor drops on saving, and the user confirmed the
page keeps that spacing. The live 4121 description matches `mod_page/description.bbcode` once both are normalised.

## Summary

`PATCH /mods/{id}` takes `summary`, but the v3 `GET` doesn't return it; the v1 API does
(`GET /v1/games/crimsondesert/mods/4121.json`). The tool doesn't handle the summary, by the user's choice.

## Open questions

- Does the description push through the API change anything else on a published page, such as its comment topic?
  The spec says a 503 means the comment topic couldn't be created. Hypothesis (medium): no, since 4639 showed no
  change, but 4639 is unpublished.
