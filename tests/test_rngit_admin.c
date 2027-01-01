/* The release fetch of reticulum-c-git-admin against manifests a hostile publisher could sign: the names in
 * them become files in the directory the command runs in. No node is connected, so a name that is not refused
 * before it is asked for ends the test with a crash. */
#define main git_admin_main
#include "../examples/reticulum_git_admin.c"
#undef main
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                  \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static rnc_identity publisher;
static url release_url;

/* a signed manifest of one artifact whose content is "content\n" */
static void write_manifest(const char *package, const char *artifact) {
  uint8_t hash[32], rsg[1024], meta[4096], out[8192];
  mp_out m = {meta, sizeof(meta), 0, 0};
  size_t n;
  FILE *f;
  CHECK(sha256_bytes("content\n", 8, hash));
  n = rsg_create(&publisher, hash, NULL, 0, NULL, 0, 0, rsg, sizeof(rsg));
  CHECK(n);
  mp_cstr(&m, "name"); mp_cstr(&m, package);
  mp_cstr(&m, "version"); mp_cstr(&m, "v1");
  mp_cstr(&m, "origin"); mp_bin(&m, release_url.destination, 16);
  mp_cstr(&m, "path"); mp_cstr(&m, release_url.rest);
  mp_cstr(&m, "artifacts"); mp_array(&m, 1);
  mp_map(&m, 2);
  mp_cstr(&m, "name"); mp_cstr(&m, artifact);
  mp_cstr(&m, "rsg"); mp_bin(&m, rsg, n);
  CHECK(!m.failed && sha256_bytes("notes", 5, hash));
  n = rsg_create(&publisher, hash, (const uint8_t *)"notes", 5, meta, m.n, 5, out, sizeof(out));
  f = fopen("manifest.rsm", "wb");
  CHECK(n && f && fwrite(out, 1, n, f) == n && !fclose(f));
}
static void put_file(const char *name, const char *text) {
  FILE *f = fopen(name, "wb");
  CHECK(f && fputs(text, f) >= 0 && !fclose(f));
}
static int fetch(const char *package, const char *artifact) {
  write_manifest(package, artifact);
  return cmd_release_fetch(&release_url, "v1:all", "manifest.rsm");
}
int main(void) {
  char dir[] = "/tmp/rnc-admin-XXXXXX", text[32] = "";
  const char *refused[] = {".bashrc", "..", ".", "", "dir/", "dir/.profile", "a\nb", "a\x1b[2Jb", "a\x7f" "b"};
  size_t i;
  FILE *f;
  CHECK(mkdtemp(dir) && !chdir(dir));
  CHECK(rnc_identity_generate(&publisher, rngit_random, NULL) == RNC_OK);
  CHECK(parse_url("rns://00112233445566778899aabbccddeeff/g/p.git", &release_url));
  /* a file that is already there and matches needs no node: the manifests made here are good ones */
  put_file("tool", "content\n");
  CHECK(fetch("p", "tool") == 0);
  for (i = 0; i < sizeof(refused) / sizeof(refused[0]); ++i)
    CHECK(fetch("p", refused[i]) == 1);
  /* the manifest itself is stored under the package name */
  CHECK(fetch(".p", "tool") == 1);
  CHECK(fetch("p\x1b[2J", "tool") == 1);
  /* another file of that name stays, and is not asked for */
  put_file("tool", "mine\n");
  CHECK(fetch("p", "tool") == 1);
  f = fopen("tool", "rb");
  CHECK(f && fgets(text, sizeof(text), f) && !fclose(f) && !strcmp(text, "mine\n"));
  /* as does a link to nowhere, which a download would have replaced */
  CHECK(!unlink("tool") && !symlink("nowhere", "tool"));
  CHECK(fetch("p", "tool") == 1);
  /* verifying what is there is about content: names are checked, files are only read */
  opt_offline = 1;
  CHECK(!unlink("tool"));
  put_file("tool", "content\n");
  CHECK(fetch("p", "tool") == 0);
  CHECK(fetch("p", ".bashrc") == 1);
  CHECK(!unlink("tool") && !unlink("manifest.rsm") && !chdir("/") && !rmdir(dir));
  puts("ok");
  return 0;
}
