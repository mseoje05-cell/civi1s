// SPDX-License-Identifier: MIT
// The policy updates launchd overrides after persistent Data mounts.
// The caller completes this operation before executing launchd.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <pexpert/pexpert.h>

int sheng_boot_watchdog_policy(void *, uint64_t);

int
sheng_boot_watchdog_policy(void *process, uint64_t scratch)
{
    proc_t p = process;
    int disable_watchdogd = 0;
    int disable_locationd = 0;
    int disable_identityservicesd = 0;
    int disable_commcenter = 0;
    PE_parse_boot_argn("disable-watchdogd", &disable_watchdogd,
        sizeof(disable_watchdogd));
    PE_parse_boot_argn("disable-locationd", &disable_locationd,
        sizeof(disable_locationd));
    PE_parse_boot_argn("disable-identityservicesd", &disable_identityservicesd,
        sizeof(disable_identityservicesd));
    PE_parse_boot_argn("disable-commcenter", &disable_commcenter,
        sizeof(disable_commcenter));

    // The overrides are regenerated before launchd reads persistent Data. fairplayd (A2 the iPad's, H2 the iPhone's) exits at once without Apple's hardware and launchd
    // keeps its port, so whoever asks it waits for ever (locationd, and Calendar behind it): with the job disabled the lookup fails instead. bluetoothd is
    // started again every 10 s to find no radio, and each of its dead processes costs runningboardd hundreds of lookups. The two update jobs would
    // fetch and prepare an iPadOS this boot chain cannot start; accessoryupdaterd checks the signatures of thousands of Matter records after a boot.
    // nfcd and seld look for an NFC controller and a secure element that no iPad has.
    // powerlogHelperd has a day of signposts read once a day, for statistics that go nowhere: ten minutes and more of a whole core.
    // cloudpaird (audioaccessoryd), seserviced, nearbyd, icloud.searchpartyd and ap.promotedcontentd poll missing BT/UWB/SE hardware or serve ads.
    // lskdd (keys for protected streams) exits with 92 here every time, and launchd starts it again every second for ever: two thirds of all that
    // the CPUs did with the display off. SepUpdateTimer does the same every 10 s, for a Secure Enclave that is not there.
    // photoanalysisd and mediaanalysisd go through all the photos (faces, scenes, text) whenever the phone charges with the display off, on two to three
    // CPUs: not wanted. Without its worker (mediaanalysisd.service) alone, mediaanalysisd asks for it twice a second for ever, so both go, and
    // with them the text one can select in a picture.
    // MTLAssetUpgraderD compiles an app's shaders ahead for Apple's GPUs: it does not know this one and aborts at every installed app.
    // The cameras' servers find no camera. disable-commcenter=1 (the iPhone's system) takes all the cellular jobs out: there is no baseband driver, and vmd asks for
    // CommCenter thousands of times a minute.
    char policy[2560];
    int policy_length = snprintf(policy, sizeof(policy),
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
        "<key>com.apple.fairplayd.A2</key><true/><key>com.apple.fairplayd.H2</key><true/><key>com.apple.bluetoothd</key><true/>"
        "<key>com.apple.bluetoothuserd</key><true/>"
        "<key>com.apple.cloudpaird</key><true/><key>com.apple.seserviced</key><true/>"
        "<key>com.apple.nearbyd</key><true/><key>com.apple.icloud.searchpartyd</key><true/>"
        "<key>com.apple.ap.promotedcontentd</key><true/>"
        "<key>com.apple.softwareupdateservicesd</key><true/><key>com.apple.mobile.softwareupdated</key><true/>"
        "<key>com.apple.accessoryupdaterd</key><true/><key>com.apple.nfcd</key><true/><key>com.apple.seld</key><true/>"
        "<key>com.apple.powerlogHelperd</key><true/><key>com.apple.lskdd</key><true/>"
        "<key>com.apple.SepUpdateTimer</key><true/><key>com.apple.photoanalysisd</key><true/>"
        "<key>com.apple.mediaanalysisd</key><true/><key>com.apple.mediaanalysisd.service</key><true/>"
        "<key>com.apple.MTLAssetUpgraderD</key><true/>"
        "<key>com.apple.applecamerad</key><true/><key>com.apple.appleh13camerad</key><true/>"
        "<key>com.apple.dietapplecamerad</key><true/><key>com.apple.dietappleh13camerad</key><true/>"
        "<key>com.apple.ptpcamerad</key><true/><key>com.apple.realitycamerad</key><true/>"
        "<key>com.apple.continuitycaptured</key><true/>%s%s%s%s</dict></plist>\n",
        disable_commcenter == 1 ?
            "<key>com.apple.CommCenter</key><true/><key>com.apple.CommCenterMobileHelper</key><true/>"
            "<key>com.apple.CommCenterRootHelper</key><true/><key>com.apple.abm-helper</key><true/>"
            "<key>com.apple.DumpBasebandCrash</key><true/><key>com.apple.cellularcertd</key><true/>"
            "<key>com.apple.wirelessinsightsd</key><true/><key>com.apple.voicemail.vmd</key><true/>" : "",
        disable_watchdogd == 1 ?
            "<key>com.apple.watchdogd</key><true/>" : "",
        disable_locationd == 1 ?
            "<key>com.apple.locationd</key><true/>" : "",
        disable_identityservicesd == 1 ?
            "<key>com.apple.identityservicesd</key><true/>" : "");
    if (policy_length < 0 || (size_t)policy_length >= sizeof(policy)) {
        return EINVAL;
    }

    const char *directory = "/private/var/db/com.apple.xpc.launchd";
    const char *path = "/private/var/db/com.apple.xpc.launchd/disabled.plist";
    const char *marker = "/private/var/db/com.apple.xpc.launchd/disabled.migrated";
    int error = copyout(directory, scratch, strlen(directory) + 1);
    int32_t result = 0;
    int fd = -1;
    if (error) {
        goto done;
    }
    struct mkdir_args md = { .path = scratch, .mode = 0755 };
    error = mkdir(p, &md, &result);
    if (error && error != EEXIST) {
        goto done;
    }
    error = copyout(path, scratch, strlen(path) + 1);
    if (error) {
        goto done;
    }
    struct open_args op = {
        .path = scratch, .flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
        .mode = 0644
    };
    error = open(p, &op, &result);
    if (error) {
        goto done;
    }
    fd = result;

    // The SystemOS environment starts at scratch + 0x400: stage policy in <= 256-byte chunks at scratch + 0x200.
    size_t bytes = strlen(policy);
    for (size_t off = 0; off < bytes; ) {
        size_t chunk = bytes - off;
        if (chunk > 256) {
            chunk = 256;
        }
        error = copyout(policy + off, scratch + 0x200, chunk);
        if (error) {
            goto done;
        }
        struct write_args wr = { .fd = fd, .cbuf = scratch + 0x200, .nbyte = chunk };
        user_ssize_t written = 0;
        error = write(p, &wr, &written);
        if (error || written != (user_ssize_t)chunk) {
            if (!error) {
                error = EIO;
            }
            goto done;
        }
        off += chunk;
    }
    struct fchown_args owner = { .fd = fd, .uid = 0, .gid = 0 };
    error = fchown(p, &owner, &result);
    if (error) {
        goto done;
    }
    struct fchmod_args mode = { .fd = fd, .mode = 0644 };
    error = fchmod(p, &mode, &result);
    if (error) {
        goto done;
    }
    struct fsync_args flush = { .fd = fd };
    error = fsync(p, &flush, &result);
    if (error) {
        goto done;
    }
    struct close_args cl = { .fd = fd };
    error = sys_close(p, &cl, &result);
    fd = -1;
    if (error) {
        goto done;
    }

    // The empty marker selects launchd's modern override loader.
    error = copyout(marker, scratch, strlen(marker) + 1);
    if (error) {
        goto done;
    }
    struct open_args mark = {
        .path = scratch, .flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
        .mode = 0644
    };
    error = open(p, &mark, &result);
    if (!error) {
        fd = result;
    } else if (error == EEXIST) {
        error = 0;
    }

done:
    if (fd >= 0) {
        struct close_args close_request = { .fd = fd };
        int close_error = sys_close(p, &close_request, &result);
        if (!error) {
            error = close_error;
        }
    }
    printf("zijin launch policy: commcenter=%d watchdogd=%d locationd=%d identityservicesd=%d "
        "disabled; status=%d\n", disable_commcenter == 1, disable_watchdogd == 1, disable_locationd == 1,
        disable_identityservicesd == 1, error);
    return error;
}
