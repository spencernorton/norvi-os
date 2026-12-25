# Releasing

GitHub is the development home. Branch from `main`, submit a pull request,
and merge after the required build, test and privacy checks pass. Keep changes
under `## Unreleased` in the changelog until preparing a release.

## Release checklist

1. Confirm the release commit is on `main`, with all required checks green.
2. Run the documented build and tests from a fresh clone. Test desktop changes
   in a disposable user session or virtual machine; test database changes against
   a disposable database. Never attach production state to CI.
3. Review changed screenshots and every frame of animations. Use a demo account,
   invented notes and a synthetic media library. Strip metadata, window titles,
   credentials, personal paths and identifying network details.
4. Update the product version and changelog together. Package metadata must agree
   with the application version. Submit those changes as a pull request.
5. Create an immutable semantic-version tag on the checked release commit:

   ```bash
   git fetch origin main --tags
   git switch main
   git merge --ff-only origin/main
   git tag vX.Y.Z
   git push origin refs/tags/vX.Y.Z
   ```

6. The tag workflow re-runs the public CI and privacy gates, proves the tag
   belongs to main, and publishes a GitHub Release with checksummed source
   and product artifacts. Desktop package candidates are built from the tag;
   container products publish versioned GHCR images and record their digests.
   Never upload local configuration, data volumes, debug logs or a private archive.
7. Verify download checksums and installation on a clean supported system.
   Update the website's guides and media when visible behavior changes.

## Native Settings candidate

The **Build desktop Settings sources** workflow retains a `native-settings-candidate` artifact for 14 days. It contains the amd64 program, the matching architecture-independent data package, their Debian sources in `source.tar.gz` and `SHA256SUMS.txt`. This separate candidate does not ship with a desktop tag.

The same workflow retains `native-icon-manager-candidate` for 14 days. Extract it in a separate directory and check its own manifest. Its `source.tar.gz` contains a native Debian source archive and descriptor at the top level. Use `dpkg-source -x icon-manager_*.dsc rebuilt` for that package.

Use artifacts from reviewed commits on `main`. Check the workflow conclusion, commit and checksums for each before testing. The checksums identify the files within that build. Archive signing is a separate distribution step.

Rebuild the Settings pair with these commands.

```sh
sha256sum --check SHA256SUMS.txt
tar -xzf source.tar.gz
dpkg-source -x source/*.dsc rebuilt
(cd rebuilt && dpkg-buildpackage -us -uc -b)
```

On a disposable Ubuntu 26.04 system with the [build dependencies](../desktop/sources/README.md), compare the full versions, including the epoch. Test both packages together on a clean installation and when upgrading. Check the launcher, Appearance, Icons and [AI Access](../desktop/sources/README.md#ai-access). Test a compatible Helios build and an older client without live reports. Restore the previous pair and confirm the previous Settings executable and preferences. Keep newer downstream builds in place.

## Clock panel and Quick Access packages

Desktop release 1.5.1 ships the all-architecture metapackage and the independent clock-panel package; release 1.6.0 adds the independent Quick Access package. They build from the tagged source archive with `dpkg-buildpackage -A -us -uc`. Releases 1.5.1 to 1.7.0 left out window glass. From 1.8.0 every release includes it again.

## Rebuild the window-glass packages

Desktop releases 1.5.0 and from 1.8.0 include the all-architecture packages, the
amd64 window-glass component, the tagged project source, and the original
Ubuntu Mutter and Blur my Shell sources. On an amd64 Ubuntu 26.04 build host
with the Debian build dependencies installed, verify and restore the complete
release before building.

```sh
sha256sum --check SHA256SUMS.txt
tar -xzf source.tar.gz
cd source
python3 -I desktop/window-glass/source-inputs.py unpack ../upstream-source.tar.gz
scripts/build.sh ../dist
```

A release fails if Ubuntu's current Mutter or GNOME Shell differs from the versions the
private libraries support. Rebuild them for the new version first.

The source lock records the upstream revision and digest for each input. The
build uses the Debian changelog timestamp and runs offline after restoring those inputs. The pull request workflow
also exercises upgrading an existing desktop and both paths for loading the
installed extension in a clean Ubuntu guest.

## Deployment and recovery

Application source and public build checks live here. Signing keys, registry
credentials, production configuration and deployment approvals live in the
operator's secret manager and private deployment system. CI artifacts are
candidates until their release and installation checks pass.

Record the running version and image digest before an upgrade. Back up state,
rehearse its restore, and preserve the previous artifact. Database migrations
can make a binary-only downgrade unsafe; recover the matching backup when a
migration is not reversible. Never mutate an existing release tag.
