/*
 * Copyright © 2026 TechLuddite
 *
 * SPDX-License-Identifier: MIT
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be included
 * in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include <glib.h>

#include "steam-runtime-tools/glib-backports-internal.h"
#include "steam-runtime-tools/graphics-drivers-json-based-internal.h"
#include "steam-runtime-tools/subprocess-internal.h"
#include "libglnx.h"

#include "tests/test-utils.h"

#include "graphics-provider.h"
#include "runtime-module.h"

typedef struct
{
  TestsOpenFdSet old_fds;
  GLnxTmpDir tmpdir;
} Fixture;

static void
setup (Fixture *f,
       gconstpointer context)
{
  g_autoptr(GError) local_error = NULL;

  f->old_fds = tests_check_fd_leaks_enter ();
  glnx_mkdtemp ("pressure-vessel-tests.XXXXXX", 0700, &f->tmpdir, &local_error);
  g_assert_no_error (local_error);
}

static void
teardown (Fixture *f,
          gconstpointer context)
{
  g_autoptr(GError) local_error = NULL;

  glnx_tmpdir_delete (&f->tmpdir, NULL, &local_error);
  g_assert_no_error (local_error);

  tests_check_fd_leaks_leave (f->old_fds);
}

static void
write_manifest (const char *root,
                const char *rel_path,
                const char *contents)
{
  g_autoptr(GError) local_error = NULL;
  g_autofree gchar *full_path = g_build_filename (root, rel_path, NULL);
  g_autofree gchar *dir_path = g_path_get_dirname (full_path);

  g_assert_no_errno (g_mkdir_with_parents (dir_path, 0755));
  g_file_set_contents (full_path, contents, -1, &local_error);
  g_assert_no_error (local_error);
}

static const IcdDetails *
find_details (const GPtrArray *details_arr,
              PvGraphicsProvider *provider,
              const char *json_path)
{
  for (size_t i = 0; i < details_arr->len; i++)
    {
      const IcdDetails *d = g_ptr_array_index (details_arr, i);
      const SrtBaseJsonGraphicsModule *m = SRT_BASE_JSON_GRAPHICS_MODULE (d->icd);

      if (d->provider == provider && g_str_equal (m->json_path, json_path))
        return d;
    }

  g_error ("Expected manifest %s in provider %s not found",
           json_path, provider->in_current_ns->path);
  return NULL;
}

static void
test_manifest_deduplicator (Fixture *f,
                            gconstpointer context)
{
  static const char * const clean_envp[] = { NULL };
  static const char asahi_json[] =
    "{\n"
    "  \"file_format_version\": \"1.0.0\",\n"
    "  \"ICD\": {\n"
    "    \"library_path\": \"/usr/lib/libvulkan_asahi.so\",\n"
    "    \"api_version\": \"1.4.305\"\n"
    "  }\n"
    "}\n";
  static const char nvidia_json[] =
    "{\n"
    "  \"file_format_version\": \"1.0.0\",\n"
    "  \"ICD\": {\n"
    "    \"library_path\": \"libGLX_nvidia.so.0\",\n"
    "    \"api_version\": \"1.4.305\"\n"
    "  }\n"
    "}\n";
  static const char x86_only_soname_json[] =
    "{\n"
    "  \"file_format_version\": \"1.0.0\",\n"
    "  \"ICD\": {\n"
    "    \"library_path\": \"libvulkan_x86_only.so\",\n"
    "    \"api_version\": \"1.4.305\"\n"
    "  }\n"
    "}\n";
  static const char rel_cross_provider_json[] =
    "{\n"
    "  \"file_format_version\": \"1.0.0\",\n"
    "  \"ICD\": {\n"
    "    \"library_path\": \"../../../lib/libvulkan_rel.so\",\n"
    "    \"api_version\": \"1.4.305\"\n"
    "  }\n"
    "}\n";
  static const char rel_diff_dir_json[] =
    "{\n"
    "  \"file_format_version\": \"1.0.0\",\n"
    "  \"ICD\": {\n"
    "    \"library_path\": \"../../../lib/libvulkan_rel_local.so\",\n"
    "    \"api_version\": \"1.4.305\"\n"
    "  }\n"
    "}\n";
  static const char rel_same_dir_json[] =
    "{\n"
    "  \"file_format_version\": \"1.0.0\",\n"
    "  \"ICD\": {\n"
    "    \"library_path\": \"../../../lib/libvulkan_rel_same.so\",\n"
    "    \"api_version\": \"1.4.305\"\n"
    "  }\n"
    "}\n";
  static const char egl_abs_json[] =
    "{\n"
    "  \"file_format_version\": \"1.0.0\",\n"
    "  \"ICD\": {\n"
    "    \"library_path\": \"/usr/lib/libEGL_mesa.so.0\"\n"
    "  }\n"
    "}\n";

  g_autofree gchar *provider_x86_dir = g_build_filename (f->tmpdir.path, "provider-x86", NULL);
  g_autofree gchar *provider_aarch64_dir = g_build_filename (f->tmpdir.path, "provider-aarch64", NULL);
  g_autoptr(SrtSubprocessRunner) runner = NULL;
  g_autoptr(GHashTable) quark_to_provider = NULL;
  g_autoptr(GPtrArray) providers = NULL;
  g_autoptr(IcdStack) stack = NULL;
  g_autoptr(GError) error = NULL;
  g_auto(PvManifestDeduplicator) vk_dedup = PV_MANIFEST_DEDUPLICATOR_INIT;
  g_auto(PvManifestDeduplicator) egl_dedup = PV_MANIFEST_DEDUPLICATOR_INIT;
  PvGraphicsProvider *provider_x86;
  PvGraphicsProvider *provider_aarch64;
  const IcdDetails *d;
  GQuark tuples[2];

  /* Provider 1 (e.g. FEX x86_64 rootfs with /usr/lib layout) */
  write_manifest (provider_x86_dir, "usr/share/vulkan/icd.d/asahi_icd.x86_64.json", asahi_json);
  write_manifest (provider_x86_dir, "usr/share/vulkan/icd.d/nvidia_icd.json", nvidia_json);
  write_manifest (provider_x86_dir, "etc/vulkan/icd.d/x86_only.json", x86_only_soname_json);
  write_manifest (provider_x86_dir, "usr/share/vulkan/icd.d/x86_only.json", x86_only_soname_json);
  write_manifest (provider_x86_dir, "usr/share/vulkan/icd.d/rel_icd.json", rel_cross_provider_json);
  write_manifest (provider_x86_dir, "etc/vulkan/icd.d/rel_diff_dir.json", rel_diff_dir_json);
  write_manifest (provider_x86_dir, "usr/share/vulkan/icd.d/rel_diff_dir.json", rel_diff_dir_json);
  write_manifest (provider_x86_dir, "usr/share/vulkan/icd.d/rel_same_a.json", rel_same_dir_json);
  write_manifest (provider_x86_dir, "usr/share/vulkan/icd.d/rel_same_b.json", rel_same_dir_json);
  write_manifest (provider_x86_dir, "usr/share/glvnd/egl_vendor.d/50_mesa.json", egl_abs_json);

  /* Provider 2 (e.g. aarch64 host with identical /usr/lib layout) */
  write_manifest (provider_aarch64_dir, "etc/vulkan/icd.d/asahi_icd.aarch64.json", asahi_json);
  write_manifest (provider_aarch64_dir, "usr/share/vulkan/icd.d/asahi_icd.aarch64.json", asahi_json);
  write_manifest (provider_aarch64_dir, "etc/vulkan/icd.d/nvidia_icd_extra.json", nvidia_json);
  write_manifest (provider_aarch64_dir, "usr/share/vulkan/icd.d/nvidia_icd.json", nvidia_json);
  write_manifest (provider_aarch64_dir, "usr/share/vulkan/icd.d/rel_icd.json", rel_cross_provider_json);
  write_manifest (provider_aarch64_dir, "usr/share/glvnd/egl_vendor.d/50_mesa.json", egl_abs_json);

  tuples[0] = g_quark_from_static_string ("x86_64-linux-gnu");
  tuples[1] = g_quark_from_static_string ("aarch64-linux-gnu");

  quark_to_provider = g_hash_table_new (g_direct_hash, g_direct_equal);
  g_hash_table_insert (quark_to_provider,
                       GUINT_TO_POINTER (tuples[1]),
                       provider_aarch64_dir);

  runner = _srt_subprocess_runner_new_full (NULL, NULL, clean_envp,
                                            NULL, NULL, NULL,
                                            SRT_TEST_FLAGS_NONE, NULL);
  providers = pv_graphics_provider_build_array (runner,
                                                provider_x86_dir,
                                                quark_to_provider,
                                                tuples,
                                                G_N_ELEMENTS (tuples),
                                                NULL,
                                                PV_RUNTIME_FLAGS_SINGLE_THREAD,
                                                &error);
  g_assert_no_error (error);
  g_assert_nonnull (providers);
  g_assert_cmpuint (providers->len, ==, 2);

  provider_x86 = g_ptr_array_index (providers, 0);
  provider_aarch64 = g_ptr_array_index (providers, 1);
  g_assert_cmpstr (provider_x86->in_current_ns->path, ==, provider_x86_dir);
  g_assert_cmpstr (provider_aarch64->in_current_ns->path, ==, provider_aarch64_dir);

  stack = icd_stack_new ();
  icd_stack_enumerate (stack, PV_RUNTIME_FLAGS_NONE, provider_x86, "x86");
  icd_stack_enumerate (stack, PV_RUNTIME_FLAGS_NONE, provider_aarch64, "aarch64");

  pv_manifest_deduplicator_init (&vk_dedup);
  pv_manifest_deduplicator_populate (&vk_dedup,
                                     (IcdDetails * const *) stack->vulkan_icd_details->pdata,
                                     stack->vulkan_icd_details->len);

  /* Byte-identical absolute-path ICDs from different providers must BOTH be kept. */
  d = find_details (stack->vulkan_icd_details, provider_x86,
                    "/usr/share/vulkan/icd.d/asahi_icd.x86_64.json");
  g_assert_false (d->is_duplicate);
  g_assert_cmpuint (d->in_n_providers, ==, 1);

  d = find_details (stack->vulkan_icd_details, provider_aarch64,
                    "/etc/vulkan/icd.d/asahi_icd.aarch64.json");
  g_assert_false (d->is_duplicate);
  g_assert_cmpuint (d->in_n_providers, ==, 1);

  /* A second byte-identical copy in the SAME provider IS a duplicate. */
  d = find_details (stack->vulkan_icd_details, provider_aarch64,
                    "/usr/share/vulkan/icd.d/asahi_icd.aarch64.json");
  g_assert_true (d->is_duplicate);

  /* Byte-identical SONAME ICDs across providers ARE deduplicated, and
   * in_n_providers counts distinct providers (2, not 3). */
  d = find_details (stack->vulkan_icd_details, provider_x86,
                    "/usr/share/vulkan/icd.d/nvidia_icd.json");
  g_assert_false (d->is_duplicate);
  g_assert_cmpuint (d->in_n_providers, ==, 2);

  d = find_details (stack->vulkan_icd_details, provider_aarch64,
                    "/etc/vulkan/icd.d/nvidia_icd_extra.json");
  g_assert_true (d->is_duplicate);

  d = find_details (stack->vulkan_icd_details, provider_aarch64,
                    "/usr/share/vulkan/icd.d/nvidia_icd.json");
  g_assert_true (d->is_duplicate);

  /* Same-provider duplicate SONAME ICD does not inflate in_n_providers. */
  d = find_details (stack->vulkan_icd_details, provider_x86,
                    "/etc/vulkan/icd.d/x86_only.json");
  g_assert_false (d->is_duplicate);
  g_assert_cmpuint (d->in_n_providers, ==, 1);

  d = find_details (stack->vulkan_icd_details, provider_x86,
                    "/usr/share/vulkan/icd.d/x86_only.json");
  g_assert_true (d->is_duplicate);

  /* Relative paths containing '/' from different providers must BOTH be kept. */
  d = find_details (stack->vulkan_icd_details, provider_x86,
                    "/usr/share/vulkan/icd.d/rel_icd.json");
  g_assert_false (d->is_duplicate);
  g_assert_cmpuint (d->in_n_providers, ==, 1);

  d = find_details (stack->vulkan_icd_details, provider_aarch64,
                    "/usr/share/vulkan/icd.d/rel_icd.json");
  g_assert_false (d->is_duplicate);
  g_assert_cmpuint (d->in_n_providers, ==, 1);

  /* Relative paths in the same provider from different manifest directories
   * resolve to different library paths (/lib/... vs /usr/lib/...) so both stay. */
  d = find_details (stack->vulkan_icd_details, provider_x86,
                    "/etc/vulkan/icd.d/rel_diff_dir.json");
  g_assert_false (d->is_duplicate);

  d = find_details (stack->vulkan_icd_details, provider_x86,
                    "/usr/share/vulkan/icd.d/rel_diff_dir.json");
  g_assert_false (d->is_duplicate);

  /* Relative paths in the same provider resolving to the same path ARE duplicates.
   * Because Vulkan ICDs within a single directory are loaded in readdir() order,
   * either file may be encountered first, so check that exactly one is kept. */
  {
    const IcdDetails *d_a = find_details (stack->vulkan_icd_details, provider_x86,
                                          "/usr/share/vulkan/icd.d/rel_same_a.json");
    const IcdDetails *d_b = find_details (stack->vulkan_icd_details, provider_x86,
                                          "/usr/share/vulkan/icd.d/rel_same_b.json");

    g_assert_cmpint (d_a->is_duplicate, !=, d_b->is_duplicate);
    g_assert_cmpuint (d_a->in_n_providers, ==, 1);
    g_assert_cmpuint (d_b->in_n_providers, ==, 1);
  }

  /* EGL ICDs with identical absolute paths across providers must also BOTH be kept. */
  pv_manifest_deduplicator_init (&egl_dedup);
  pv_manifest_deduplicator_populate (&egl_dedup,
                                     (IcdDetails * const *) stack->egl_icd_details->pdata,
                                     stack->egl_icd_details->len);

  d = find_details (stack->egl_icd_details, provider_x86,
                    "/usr/share/glvnd/egl_vendor.d/50_mesa.json");
  g_assert_false (d->is_duplicate);
  g_assert_cmpuint (d->in_n_providers, ==, 1);

  d = find_details (stack->egl_icd_details, provider_aarch64,
                    "/usr/share/glvnd/egl_vendor.d/50_mesa.json");
  g_assert_false (d->is_duplicate);
  g_assert_cmpuint (d->in_n_providers, ==, 1);
}

int
main (int argc,
      char **argv)
{
  _srt_setenv_disable_gio_modules ();

  _srt_tests_init (&argc, &argv, NULL);

  g_test_add ("/runtime-module/manifest-deduplicator", Fixture, NULL,
              setup, test_manifest_deduplicator, teardown);

  return g_test_run ();
}
