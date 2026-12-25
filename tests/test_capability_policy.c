#include "capability_policy.h"
#include "md_test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_policy(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    MD_CHECK(f);
    MD_CHECK(fputs(text, f) >= 0);
    MD_CHECK(!fclose(f));
}

int main(void) {
#ifdef __APPLE__
    char dir[] = "/private/tmp/md-features-XXXXXX";
#else
    char dir[] = "/tmp/md-features-XXXXXX";
#endif
    MD_CHECK(mkdtemp(dir));
    char path[256], alias[256];
    snprintf(path, sizeof(path), "%s/policy.json", dir);
    snprintf(alias, sizeof(alias), "%s/alias", dir);
    MdCapabilityPolicy policy;
    MD_CHECK(md_capability_policy_load(NULL, &policy) && !policy.enabled && !policy.stdio);
    MD_CHECK(!md_capability_policy_load("relative.json", &policy));
    write_policy(path, "{\"v\":1,\"enabled\":[\"screenshot\",\"audio-record\",\"files-write\"],"
        "\"audio_source\":\"test-source\",\"read_roots\":[{\"id\":\"in\",\"path\":\"/fixture/export\"}],"
        "\"write_roots\":[{\"id\":\"out\",\"path\":\"/fixture/drop\"}],\"clipboard_drop\":\"out\"}");
    MD_CHECK(!chmod(path, 0600));
    MD_CHECK(md_capability_policy_load(path, &policy));
    MD_CHECK(policy.enabled == (MD_FEATURE_SCREENSHOT | MD_FEATURE_AUDIO_RECORD | MD_FEATURE_FILES_WRITE));
    MD_CHECK(policy.stdio == policy.enabled && policy.write_count == 1 && policy.read_count == 1);
    MD_CHECK(!strcmp(policy.clipboard_drop, "out") && !strcmp(policy.audio_source, "test-source"));

    MD_CHECK(!chmod(path, 0644));
    MD_CHECK(!md_capability_policy_load(path, &policy));
    MD_CHECK(!chmod(path, 0600));
    MD_CHECK(!symlink(path, alias));
    MD_CHECK(!md_capability_policy_load(alias, &policy));
    MD_CHECK(!unlink(alias));
    MD_CHECK(!link(path, alias));
    MD_CHECK(!md_capability_policy_load(path, &policy));
    MD_CHECK(!unlink(alias));

    const char *bad[] = {
        "[]", "{}", "{\"v\":2}", "{\"v\":1,\"v\":1}", "{\"v\":1,\"unknown\":0}",
        "{\"v\":1,\"enabled\":[\"screenshot\",\"screenshot\"]}",
        "{\"v\":1,\"enabled\":[\"video\"]}", "{\"v\":1,\"stdio\":[\"screenshot\"]}",
        "{\"v\":1,\"enabled\":[\"audio-live\"]}", "{\"v\":1,\"audio_source\":true}",
        "{\"v\":1,\"clipboard_drop\":\"missing\"}",
        "{\"v\":1,\"read_roots\":[{\"id\":\"bad/\",\"path\":\"/export\"}]}",
        "{\"v\":1,\"read_roots\":[{\"id\":\"read\",\"path\":\"relative\"}]}",
        "{\"v\":1,\"read_roots\":[{\"id\":\"read\",\"path\":\"/export/../drop\"}]}",
        "{\"v\":1,\"read_roots\":[{\"id\":\"read\",\"path\":\"/export\",\"oops\":true}]}",
        "{\"v\":1,\"read_roots\":[{\"id\":\"read\",\"path\":\"/export\"},{\"id\":\"read\",\"path\":\"/separate\"}]}",
        ("{\"v\":1,\"read_roots\":[{\"id\":\"read\",\"path\":\"/export\"}],"
         "\"write_roots\":[{\"id\":\"drop\",\"path\":\"/export/drop\"}]}"),
        "{\"v\":1,\"shell_executable\":\"sh\"}", "{\"v\":1,\"shell_executable\":\"bin/sh\"}",
        "{\"v\":1,\"shell_executable\":\"/bin/../bin/sh\"}", "{\"v\":1,\"shell_executable\":\"/bin/\"}",
        "{\"v\":1,\"shell_executable\":\"\"}", "{\"v\":1,\"shell_executable\":[\"/bin/sh\"]}",
        "{\"v\":1,\"shell_cwd\":\"./work\"}", "{\"v\":1,\"shell_cwd\":\"/work/./x\"}",
        "{\"v\":1,\"shell_cwd\":7}",
    };
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i) {
        write_policy(path, bad[i]);
        MD_CHECK(!md_capability_policy_load(path, &policy));
        MD_CHECK(policy.enabled == (MD_FEATURE_SCREENSHOT | MD_FEATURE_AUDIO_RECORD | MD_FEATURE_FILES_WRITE));
    }
    write_policy(path, "{\"v\":1,\"enabled\":[\"screenshot\"],\"stdio\":[]}");
    MD_CHECK(md_capability_policy_load(path, &policy) && policy.enabled == MD_FEATURE_SCREENSHOT && !policy.stdio);
    MD_CHECK(!policy.shell_executable[0] && !policy.shell_cwd[0]);
    /* Shape only: existence and type are checked by the launcher at startup. */
    write_policy(path, "{\"v\":1,\"enabled\":[\"shell\"],\"shell_executable\":\"/bin/sh\","
        "\"shell_cwd\":\"/fixture/work\"}");
    MD_CHECK(md_capability_policy_load(path, &policy) && policy.enabled == MD_FEATURE_SHELL);
    MD_CHECK(!strcmp(policy.shell_executable, "/bin/sh") && !strcmp(policy.shell_cwd, "/fixture/work"));
    MD_CHECK(!unlink(path));
    MD_CHECK(!rmdir(dir));
    return md_test_report();
}
