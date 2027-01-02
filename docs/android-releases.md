# Android releases

`.github/workflows/android-alpha.yml` publishes an ARM64 Android App Bundle
(AAB) with Iroh for `org.n2t.android` to **Google Play Internal testing and
Closed testing (Alpha)**. The workflow builds and signs one AAB, uploads it
once, assigns its version code to both tracks as a completed release, then
validates and commits one Play edit. An update failure discards the edit.
The workflow targets these two testing tracks and leaves tester lists alone.
It runs on manual dispatch from `main` and pushes to `main` touching
`android/**`, `iroh/**`, `libn2t/**`, `platform/**`, `protocol/**`, the workflow
itself, `.github/publish-android.sh` or `tests/test_android_play.sh`.
An active run finishes. A newer pending run can replace an older pending run.

## One-time setup

### Play Console

1. Open the existing `org.n2t.android` app and check [Play App Signing](https://developer.android.com/studio/publish/app-signing).
   Use its registered upload key. Keep the keystore outside the checkout and
   back it up with the alias and passwords securely offline. Only generate a
   key if initial enrollment still needs one.

   ```sh
   keytool -genkeypair -keystore "$HOME/n2t-upload.jks" -storetype JKS \
     -alias upload -keyalg RSA -keysize 2048 -validity 10000
   ```

2. If an internal release exists, skip the manual rollout. Otherwise
   [build and sign](https://developer.android.com/build/building-cmdline)
   from the repository root on Linux with the Android SDK, NDK and Rust
   `aarch64-linux-android` target installed. Substitute the registered keystore
   and alias and a version code above all previous uploads.

   ```bash
   set -eo pipefail
   android/gradlew -p android -Pn2tVersionCode=1 :app:bundleRelease
   jarsigner -keystore "$HOME/n2t-upload.jks" -signedjar "$HOME/n2t-first.aab" \
     android/app/build/outputs/bundle/release/app-release.aab upload
   jarsigner -verify -strict -keystore "$HOME/n2t-upload.jks" \
     "$HOME/n2t-first.aab" upload | grep -Fx 'jar verified.'
   ```

   Only after verification succeeds, complete the declarations and roll out
   the signed AAB under **Testing → Internal testing**.

3. Record the current **Internal testing** and **Closed testing → Alpha**
   release version codes and the
   highest code ever uploaded across all tracks, including inactive bundles
   and drafts. Confirm Alpha is the existing track with the intended tester
   group. Record the codes for track discovery and keep the existing group
   and its membership in place.

### Google Cloud and Play permissions

Enable the
[Publisher API](https://developers.google.com/android-publisher/getting_started)
and [Workload Identity Federation](https://cloud.google.com/iam/docs/workload-identity-federation-with-deployment-pipelines)
APIs in the selected Cloud project. Get the GitHub IDs from the release repository.

```sh
gcloud services enable androidpublisher.googleapis.com iam.googleapis.com \
  cloudresourcemanager.googleapis.com iamcredentials.googleapis.com sts.googleapis.com
gh api 'repos/{owner}/{repo}' --jq '[.full_name, .id, .owner.id] | @tsv'
```

Create a dedicated service account without a JSON key. Create a dedicated
pool and GitHub OIDC provider with issuer
`https://token.actions.githubusercontent.com` and the default audience.
Map `google.subject=assertion.sub` and each claim below as
`attribute.NAME=assertion.NAME` (for example, `attribute.repository_id=assertion.repository_id`).
Require **all** of these [claims](https://docs.github.com/en/actions/reference/security/oidc)
in the provider condition. Substitute the numeric IDs and exact repository name.

```text
assertion.repository_id == 'REPO_ID' &&
assertion.repository_owner_id == 'OWNER_ID' &&
assertion.workflow_ref == 'OWNER/REPO/.github/workflows/android-alpha.yml@refs/heads/main' &&
assertion.ref == 'refs/heads/main' &&
assertion.event_name in ['push', 'workflow_dispatch'] &&
assertion.environment == 'google-play-internal'
```

Grant `roles/iam.workloadIdentityUser` on that service account to
`principalSet://iam.googleapis.com/projects/PROJECT_NUMBER/locations/global/workloadIdentityPools/POOL/attribute.repository_id/REPO_ID`.
The deploy job needs `id-token: write` for OIDC and requests the
`https://www.googleapis.com/auth/androidpublisher` OAuth scope.
In Play Console **Users and permissions**, invite the service account email
for this app only. Grant [Release apps to testing tracks](https://support.google.com/googleplay/android-developer/answer/9844686?hl=en)
and required read access. Leave production and account-wide permissions off.

### Required review queue setup

Before enabling publishing, secure the app's review queue.
A [Play API commit](https://developers.google.com/android-publisher/concurrency-considerations)
can send unrelated pending Console changes for review, even when CI updates
only the internal track. `ERROR_IF_IN_REVIEW` blocks commits while changes
are already in review. It does **not** protect unsent changes.

1. In **Publishing overview**, submit or discard all unsent changes for this
   app and wait for any active reviews to finish.
2. Check [managed publishing](https://support.google.com/googleplay/android-developer/answer/9859654)
   in Publishing overview. If enabled, an approved Alpha release can require
   **Publish changes**. Internal testing is generally exempt. Decide whether
   the app-wide setting should remain enabled with the Play Console owner.
3. Keep the app's review queue exclusive to this workflow. Before anyone
   makes changes in Play Console or through another publisher, run
   `gh workflow disable android-alpha.yml` and wait for all in-flight and
   pending runs to finish. After the changes, clear the queue as in step 1,
   then run `gh workflow enable android-alpha.yml`.

If you cannot guarantee exclusive access, require a reviewer on the
`google-play-internal` environment to check the queue before each deployment.
The workflow leaves `changesNotSentForReview` unset so Play can submit the
release when permitted. A successful commit records both releases in Play.
Check Publishing overview for Alpha review, approval, and availability. If
Play requires declarations or other setup, complete them in Console before
retrying.

### GitHub Actions

Set the required **repository variable** `ANDROID_VERSION_CODE_BASE` once to
the historical maximum above (nonnegative integer, zero if unused). CI passes
the sum of `ANDROID_VERSION_CODE_BASE + github.run_number` via
`-Pn2tVersionCode` alongside `-Pn2tIroh=true`.
Keep the base fixed across runs. [Reruns](https://docs.github.com/en/actions/reference/workflows-and-actions/contexts)
keep the same run number, so the version code is stable only while the base
stays fixed. After any base change, dispatch a fresh run on `main`.
The [version code](https://developer.android.com/studio/publish/versioning)
must be at most `2100000000`. The override leaves `versionName` unchanged.

Protect `main` and restrict the [deployment environment](https://docs.github.com/en/actions/how-tos/deploy/configure-and-manage-deployments/manage-environments)
`google-play-internal` to that branch. Configure these values there.

| Environment setting | Value |
|---|---|
| Variable `GCP_WORKLOAD_IDENTITY_PROVIDER` | `projects/PROJECT_NUMBER/locations/global/workloadIdentityPools/POOL/providers/PROVIDER` |
| Variable `GCP_SERVICE_ACCOUNT` | Service account email |
| Required variable `PLAY_INTERNAL_TRACK` | Exact verified identifier, `internal` or `qa` |
| Required variable `PLAY_CLOSED_TRACK` | Exact verified identifier for the existing Alpha track |
| Secret `ANDROID_UPLOAD_KEYSTORE_BASE64` | Single-line Base64 of the upload keystore |
| Secret `ANDROID_KEYSTORE_PASSWORD` | Keystore password |
| Secret `ANDROID_KEY_ALIAS` | Upload key alias |
| Secret `ANDROID_KEY_PASSWORD` | Upload key password |

### Verify track identifiers

Use the discovery input from remote `main` to call
[tracks.list](https://developers.google.com/android-publisher/api-ref/rest/v3/edits.tracks/list)
with the same Actions identity and concurrency group as deploy.

```sh
gh workflow run android-alpha.yml --ref main -f discover_tracks=true
```

In the **List Google Play tracks** step, check the sanitized identifiers,
release statuses, and version codes. Discovery creates and deletes a
temporary edit without building, signing, uploading, or committing. Keep
other publishers idle during discovery because a new edit can invalidate
another edit opened by the same identity.

Match the API IDs to the existing **Internal testing** and **Closed testing →
Alpha** tracks in Play Console. If releases are absent or share the same
code, use the Console track details to confirm the mapping before setting
the variables. A custom closed track can be named `qa`. Publishing requires
two distinct IDs, each appearing exactly once in the API response. Missing
or ambiguous IDs cause the run to list the available tracks and fail before
uploading. The workflow's first qualifying push can fail at this check if
the Alpha variable is still unset. Complete the
[review queue setup](#required-review-queue-setup) before a publishing dispatch.

## Run and recover

```sh
gh workflow run android-alpha.yml --ref main
gh run list --workflow android-alpha.yml --branch main
gh run view RUN_ID --log-failed
```

CI runs Linux host JNI checks, mocked Publisher API tests, locked Rust tests
and Android debug and release JVM tests, then `bundleRelease`. It uses no
devices or emulators. The separate deploy job signs and verifies the AAB with
`jarsigner` and checks [16 KB ELF LOAD alignment](https://developer.android.com/guide/practices/page-sizes)
in both `libn2t_android.so` and `libn2t_iroh.so`.

- Confirm the same version code in **Testing → Internal testing** and
  **Testing → Closed testing → Alpha**. Verify the release is available to
  testers and check **Publishing overview** for any review or manual publish
  step. If an active review blocked the commit, wait for it to finish.
- For a transient failure before upload, use `gh run rerun RUN_ID --failed`
  only if the base is unchanged and the commit is still the tip of `main`.
  The deploy job checks the tip before signing, even when you rerun only
  failed jobs. If it cannot confirm a match, dispatch a fresh run on `main`.
  Signing again can change the AAB's SHA-256.
  The publisher accepts a reused code only if the signed hash matches and
  both tracks already contain the expected completed release. It rejects
  partial or conflicting states. After an uncertain commit, check both
  tracks before retrying. If the release is already committed to both,
  follow its status in Publishing overview.
  For a used code or a rollback,
  dispatch a fresh run on corrected or reverted `main` with a higher code.
  If external uploads overtook CI, raise the base to the new historical maximum first.
- For access errors, check the OIDC claims, IAM binding and Play invitation.
  For signing errors, compare `keytool -list -v -keystore "$HOME/n2t-upload.jks" -alias upload`
  with Play's **upload** certificate. Request an upload key reset if lost or
  compromised and update the environment secrets.

## Local checks and APKs

Debug and release builds include Iroh by default. The Iroh build requires
Linux x86-64 and Rust with the Android ARM64 target
(`rustup target add aarch64-linux-android`).
To build and run Android unit tests without Rust, pass `-Pn2tIroh=false`.
This omits `libn2t_iroh.so` and the `ACCESS_NETWORK_STATE` permission from the APK.

```sh
android/gradlew -p android -Pn2tIroh=false :app:testDebugUnitTest :app:assembleDebug
```

From the repository root, run these independently as needed.

```sh
bash tests/test_android_play.sh
(cd iroh && cargo test --locked -p n2t-iroh-android)
android/gradlew -p android :app:testDebugUnitTest :app:testReleaseUnitTest
android/gradlew -p android :app:assembleDebug
android/gradlew -p android -Pn2tQa=true :app:assembleDebug
```

Local APKs remain available under `android/app/build/outputs/apk/`. A debug
APK with the Play package name and a different signing certificate cannot
update the Play install. Use `org.n2t.android.qa` (last command) alongside it.
Uninstalling to switch certificates removes local app data.
