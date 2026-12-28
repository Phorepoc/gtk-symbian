# Copyright The Phorepoc Authors
# SPDX-License-Identifier: LGPL-2.0-or-later
"""rc_image_lists.py GTKDIR -- gtk/gtkrc.c: while an rc file is parsed, a directory of images is listed once and "is this file there" is answered from the list.
The parser asks that for every image a theme names. On Symbian one such question costs about 8 ms in a directory of some hundred files (the file server walks the directory
each time), a listing of the whole directory 3 ms: the alpha theme (420 names) took 6.5 s of every program's start. The lists live only as long as the parse; a name that is
not in the list is still looked for the usual way."""
import sys

P = sys.argv[1] + "/gtk/gtkrc.c"
s = open(P, encoding="latin-1", newline="").read()
if "phe_rc_lists" in s:
    sys.exit(0)


def sub(a, b):
    global s
    assert s.count(a) == 1, (a, s.count(a))
    s = s.replace(a, b)


sub("  if (g_file_test (buf, G_FILE_TEST_EXISTS))\n    return buf;\n", "  if (phe_rc_listed (buf) || g_file_test (buf, G_FILE_TEST_EXISTS))\n    return buf;\n")
sub('''static void
gtk_rc_parse_any (GtkRcContext *context,
		  const gchar  *input_name,
		  gint		input_fd,
		  const gchar  *input_string)
{
''', '''/* directory -> the set of the names in it (lower case: the file system does not tell cases apart); only during a parse */
static GHashTable *phe_rc_lists = NULL;
static gint phe_rc_depth = 0;

static gboolean
phe_rc_listed (const gchar *path)
{
  gchar *dir, *base, *low;
  GHashTable *names;
  gboolean found;

  if (!phe_rc_lists)
    return FALSE;
  dir = g_path_get_dirname (path);
  names = g_hash_table_lookup (phe_rc_lists, dir);
  if (!names)
    {
      GDir *d = g_dir_open (dir, 0, NULL);
      const gchar *name;

      names = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
      while (d && (name = g_dir_read_name (d)))
        g_hash_table_add (names, g_ascii_strdown (name, -1));
      if (d)
        g_dir_close (d);
      g_hash_table_insert (phe_rc_lists, g_strdup (dir), names);
    }
  base = g_path_get_basename (path);
  low = g_ascii_strdown (base, -1);
  found = g_hash_table_contains (names, low);
  g_free (low);
  g_free (base);
  g_free (dir);
  return found;
}

static void
gtk_rc_parse_any (GtkRcContext *context,
		  const gchar  *input_name,
		  gint		input_fd,
		  const gchar  *input_string)
{
''')
sub("  scanner = gtk_rc_scanner_new ();\n", """  if (phe_rc_depth++ == 0)
    phe_rc_lists = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, (GDestroyNotify) g_hash_table_destroy);
  scanner = gtk_rc_scanner_new ();
""")
i = s.index("static gboolean\nphe_rc_listed"); i = s.index("  g_scanner_destroy (scanner);\n}\n", i)       # the end of gtk_rc_parse_any
s = s[:i] + """  g_scanner_destroy (scanner);
  if (--phe_rc_depth == 0)
    {
      g_hash_table_destroy (phe_rc_lists);
      phe_rc_lists = NULL;
    }
}
""" + s[i + len("  g_scanner_destroy (scanner);\n}\n"):]
open(P, "w", encoding="latin-1", newline="").write(s)
print("gtkrc.c: image directories are listed once per parse")
