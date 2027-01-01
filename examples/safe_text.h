/* Text that came from somewhere else, made fit to show on a terminal: escape sequences in a file name, a signature's
 * metadata or an announcement would otherwise be carried out by the terminal of whoever looks at it. */
#ifndef SAFE_TEXT_H
#define SAFE_TEXT_H
#include <stddef.h>
/* Length of the character at p, and whether it may be shown: not a control character (the tab may), not a Unicode
 * line or paragraph separator or a control of the writing direction, and valid UTF-8. */
static inline size_t safe_char(const unsigned char *p, size_t n, int *shown) {
  unsigned long code;
  size_t need, i;
  *shown = 0;
  if (p[0] < 0x80) {
    *shown = p[0] == '\t' || (p[0] >= 0x20 && p[0] != 0x7f);
    return 1;
  }
  need = p[0] >= 0xc2 && p[0] <= 0xdf ? 1 : (p[0] & 0xf0) == 0xe0 ? 2 : p[0] >= 0xf0 && p[0] <= 0xf4 ? 3 : 0;
  if (!need || need >= n)
    return 1;
  code = p[0] & (0x3fu >> need);
  for (i = 1; i <= need; ++i) {
    if ((p[i] & 0xc0) != 0x80)
      return 1;
    code = code << 6 | (p[i] & 0x3fu);
  }
  if ((need == 2 && code < 0x800) || (need == 3 && (code < 0x10000 || code > 0x10ffff)) ||
      (code >= 0xd800 && code <= 0xdfff))
    return 1;
  *shown = code >= 0xa0 && !(code >= 0x2028 && code <= 0x202e) && !(code >= 0x2066 && code <= 0x2069);
  return need + 1;
}
/* Replaces everything else by a question mark, in place; line breaks stay if `lines` is set. Returns the new size. */
static inline size_t safe_bytes(char *text, size_t n, int lines) {
  size_t i = 0, o = 0, k;
  while (i < n) {
    int shown;
    size_t len = safe_char((const unsigned char *)text + i, n - i, &shown);
    if (shown || (lines && text[i] == '\n'))
      for (k = 0; k < len; ++k)
        text[o++] = text[i + k];
    else
      text[o++] = '?';
    i += len;
  }
  return o;
}
static inline char *safe_text(char *text) {
  size_t n = 0;
  while (text[n])
    ++n;
  text[safe_bytes(text, n, 0)] = 0;
  return text;
}
#endif
