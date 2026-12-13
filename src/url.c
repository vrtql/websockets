#include <string.h>
#include <ctype.h>
#include "url.h"

/**
 * URI Schemes
 * http://en.wikipedia.org/wiki/URI_scheme
 */

static const char *URL_SCHEMES[] = {
  // official IANA registered schemes
  "aaa", "aaas", "about", "acap", "acct", "adiumxtra", "afp", "afs", "aim", "apt", "attachment", "aw",
  "beshare", "bitcoin", "bolo", "callto", "cap", "chrome", "crome-extension", "com-evenbrite-attendee",
  "cid", "coap", "coaps","content", "crid", "cvs", "data", "dav", "dict", "lna-playsingle", "dln-playcontainer",
  "dns", "dtn", "dvb", "ed2k", "facetime", "fax", "feed", "file", "finger", "fish","ftp", "geo", "gg","git",
  "gizmoproject", "go", "gopher", "gtalk", "h323", "hcp", "http", "https", "iax", "icap", "icon","im",
  "imap", "info", "ipn", "ipp", "irc", "irc6", "ircs", "iris", "iris.beep", "iris.xpc", "iris.xpcs","iris.lws",
  "itms", "jabber", "jar", "jms", "keyparc", "lastfm", "ldap", "ldaps", "magnet", "mailserver","mailto",
  "maps", "market", "message", "mid", "mms", "modem", "ms-help", "mssettings-power", "msnim", "msrp",
  "msrps", "mtqp", "mumble", "mupdate", "mvn", "news", "nfs", "ni", "nih", "nntp", "notes","oid",
  "paquelocktoken", "pack", "palm", "paparazzi", "pkcs11", "platform", "pop", "pres", "prospero", "proxy",
  "psyc","query", "reload", "res", "resource", "rmi", "rsync", "rtmp","rtsp",  "secondlife", "service","session",
  "sftp", "sgn", "shttp", "sieve", "sip", "sips", "skype", "smb", "sms", "snews", "snmp", "soap.beep","soap.beeps",
  "soldat", "spotify", "ssh", "steam", "svn", "tag", "teamspeak", "tel", "telnet", "tftp", "things","thismessage",
  "tn3270", "tip", "tv", "udp", "unreal", "urn", "ut2004", "vemmi","ventrilo", "videotex", "view-source", "wais","webcal",
  "ws", "wss", "wtai", "wyciwyg", "xcon", "xcon-userid", "xfire","xmlrpc.beep",  "xmlrpc.beeps", "xmpp", "xri","ymsgr",

  // unofficial schemes
  "javascript", "jdbc", "doi"
};

#ifndef HAVE_STRDUP
// non C99 standard functions
#if __POSIX_C_SOURCE__ < 200809L
char *
strdup (const char *str) {
  int n = strlen(str) + 1;
  char *dup = (char *) malloc(n);
  if (dup) strcpy(dup, str);
  return dup;
}
#endif
#endif


static char *
strff (const char* ptr, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    (void) *ptr++;
  }

  return strdup(ptr);
}


// Copy of the first n bytes of s as a new string. NULL when n is 0 or when
// there is no memory.
static char *
copy_n (const char* s, size_t n) {
  if (n == 0) return NULL;
  char *ret = (char *) malloc(n + 1);
  if (!ret) return NULL;
  memcpy(ret, s, n);
  ret[n] = '\0';
  return ret;
}


// Copy of s up to the first byte that is in stop, or the end. NULL when that
// part is empty. (The sscanf "m" modifier is not in every C library.)
static char *
copy_until (const char* s, const char* stop) {
  return copy_n(s, strcspn(s, stop));
}


// Copy of the first word of s: leading white space is skipped and the word
// ends at the next white space. NULL when there is no word.
static char *
copy_word (const char* s) {
  while (isspace((unsigned char) *s)) s++;
  size_t n = 0;
  while (s[n] != '\0' && !isspace((unsigned char) s[n])) n++;
  return copy_n(s, n);
}


static char *
get_part (const char* url, const char *format, int l) {
  bool has = false;
  char *tmp = strdup(url);
  char *tmp_url = strdup(url);
  char *fmt_url = strdup(url);
  char *ret = NULL;

  if (!tmp || !tmp_url || !fmt_url) {
    // C-URL-9: free the strdups that DID succeed before the early return.
    free(tmp);
    free(tmp_url);
    free(fmt_url);
    return NULL;
  }

  strcpy(tmp, "");
  strcpy(fmt_url, "");

  // move pointer exactly the amount
  // of characters in the `prototcol` char
  // plus 3 characters that represent the `://`
  // part of the url
  // Bound the advance by the original length. fmt_url is strdup(url) with a NUL
  // forced at [0] (the rest still holds the url bytes), so strff intentionally
  // reads past that internal NUL -- but advancing MORE than strlen(url) walks
  // off the end of the buffer (a 1-byte over-read). Valid offsets are always
  // < strlen(url), so clamping changes nothing for them.
  int adv = ((size_t)l > strlen(url)) ? (int)strlen(url) : l;
  char* fmt_url_new = strff(fmt_url, adv);
  free(fmt_url);
  fmt_url = fmt_url_new;

  // [vws U-getpart] strff strdup's its input and can return NULL (OOM);
  // sscanf(NULL, ...) below was undefined. Bail like the strdup guards above.
  if (fmt_url == NULL) {
    free(tmp);
    free(tmp_url);
    return NULL;
  }

  // format is always one of the literal scan patterns passed by the callers
  // in this file.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-nonliteral"
  sscanf(fmt_url, format, tmp);
#pragma GCC diagnostic pop

  if (0 != strcmp(tmp, tmp_url)) {
    has = true;
    ret = strdup(tmp);
  }

  free(tmp);
  free(tmp_url);
  free(fmt_url);

  return has? ret : NULL;
}

// url_parse: split url into its parts (url_data_t, freed with url_free).
// Returns NULL when the scheme is not a known one, or when the scheme is not
// followed by "://" (for example "ws:/", "ws:" or "mailto:x"). An empty host
// ("ws://", "ws://:80/x") gives host "". User-info is taken only from the
// authority, which ends at the first '/', '?' or '#'. A URL with a query or a
// fragment and no path ("http://h?k=v") parses like the same URL with the path
// "/" written out ("http://h/?k=v").
url_data_t*
url_parse (char* url) {
  url_data_t *data = (url_data_t *) calloc(1, sizeof(url_data_t));
  if (!data) return NULL;

  // [vws U5] data->href is set at the END of a successful parse (see the bottom
  // of this function), NOT here. url_parse previously stored the CALLER's uri
  // pointer unowned (url_free left it alone), but socket_handshake reads
  // c->url->href as the Origin header on every (re)connect -- a dangling read
  // once the caller's uri buffer went out of scope. We now own a copy, but
  // strdup it LAST so this extra allocation does not shift the malloc sequence
  // the OOM-injection tests pin to the earlier parse steps. calloc left href
  // NULL, and url_free tolerates a NULL href on the failure paths below.
  char *tmp_url = strdup(url);

  char *protocol = url_get_protocol(tmp_url);
  if (!protocol) {
    free(tmp_url);
    free(data);
    return NULL;
  }
  // The scheme must be followed by "://". Every offset below is taken as
  // strlen(scheme) + 3, so a URL such as "ws:/", "ws:" or a bare "im" would
  // start the scans past the end of the string. Such a URL is refused (NULL).
  if (strncmp(tmp_url + strlen(protocol), "://", 3) != 0) {
    free(protocol);
    free(tmp_url);
    free(data);
    return NULL;
  }
  // length of protocol plus ://
  const size_t protocol_len = strlen(protocol) + 3;
  data->protocol = protocol;

  const bool is_ssh = url_is_ssh(protocol);

  size_t auth_len = 0;
  // [vws U2] '@' delimits userinfo only when it appears in the authority
  // component -- before the first '/' that starts the path. A bare
  // strstr(tmp_url, "@") matched '@' anywhere, so a URL like
  // "ws://host/path?to=a@b.com" misparsed the query's '@' as auth and mangled
  // host/path. Restrict the search to after "scheme://" (protocol_len, the same
  // offset get_part uses) and require it before the first path '/'. ssh scp-form
  // "git@host:path" has no such '/', so its authority runs to the end. Also
  // NULL-check the get_part result BEFORE strlen -- get_part returns NULL on no
  // match, and the old code called strlen(data->auth) first (crash).
  // The authority also ends at a '?' or '#': with no path, an '@' in the query
  // or the fragment ("http://h?k=a@b") is not user-info.
  const char* at        = strchr(tmp_url + protocol_len, '@');
  const char* authority = tmp_url + protocol_len;
  const char* auth_end  = authority + strcspn(authority, "/?#");
  if (at != NULL && at < auth_end) {
    data->auth = get_part(tmp_url, "%[^@]", protocol_len);
    if (data->auth != NULL) auth_len = strlen(data->auth) + 1;
  }

  // The hostname ends where the authority ends: at the first '/', '?' or '#'
  // (the same bound as the '@' test above).
  char *hostname = (is_ssh)
    ? get_part(tmp_url, "%[^:]", protocol_len + auth_len)
    : get_part(tmp_url, "%[^/?#]", protocol_len + auth_len);

  if (!hostname) {
    free(tmp_url);
    url_free(data);
    return NULL;
  }
  const size_t hostname_len = strlen(hostname);
  char *tmp_hostname = strdup(hostname);
  data->hostname = hostname;

  char *host = (char *) malloc((strlen(tmp_hostname)+1));
  if (!host) {
    // C-URL-8: check the malloc BEFORE sscanf writes through host (was a
    // use-before-check: on OOM the sscanf at the old :132 dereferenced NULL,
    // which made this !host cleanup dead-because-of-the-bug). Reordered; free
    // tmp_hostname on this path too.
    free(tmp_hostname);
    free(tmp_url);
    url_free(data);
    return NULL;
  }
  // An empty hostname, or one that starts with ':' ("ws://", "ws://:80/x"),
  // matches nothing and sscanf stores nothing: start host as "" so it is
  // always a terminated string.
  host[0] = '\0';
  sscanf(tmp_hostname, "%[^:]", host);
  free(tmp_hostname);
  data->host = host;

  const size_t host_len = strlen(host);
  if (hostname_len > host_len) {
    data->port = strff(hostname, host_len + 1); // +1 for ':' char;
  } else {
    data->port = NULL;
  }

  // With no path, the byte after the hostname is the '?' or '#' itself: keep
  // the whole remainder, so the path built below is "/" followed by the query
  // or the fragment ("http://h?k=v" gives path "/?k=v").
  const size_t path_off  = protocol_len + auth_len + hostname_len;
  const char   path_at   = tmp_url[path_off];
  const bool   no_path   = (path_at == '?' || path_at == '#');
  const char*  path_scan = (no_path) ? "%s" : "/%s";

  char *tmp_path = (is_ssh)
    ? get_part(tmp_url, ":%s", path_off)
    : get_part(tmp_url, path_scan, path_off);

  char *path = (char *) malloc((strlen(tmp_path) + 2));
  if (!path) {
    // C-URL-10: the !path cleanup leaked tmp_path (the get_part result). Free
    // it here, matching the symmetric cleanups elsewhere in url_parse.
    free(tmp_path);
    free(tmp_url);
    url_free(data);
    return NULL;
  }
  if (is_ssh) {
    sprintf(path, "%s", tmp_path);
  } else {
    sprintf(path, "/%s", tmp_path);
  }
  data->path = path;

  char *pathname = (char *) malloc((strlen(tmp_path) + 2));
  free(tmp_path);
  if (!pathname) {
    free(tmp_url);
    url_free(data);
    return NULL;
  }
  // [vws U1] pathname comes from malloc (uninitialized). The old
  // strcat(pathname, "") scanned that uninitialized heap for a NUL to append
  // at -- a wild read, and a 1-byte OOB write when no NUL fell inside the
  // buffer. It was also pointless (appending ""). Terminate the buffer instead:
  // this both removes the wild scan and gives a clean empty string when the
  // sscanf below matches nothing (e.g. a path that begins with '?' or '#').
  pathname[0] = '\0';
  tmp_path = strdup(path);
  // [vws U4] Scanset is "%[^?#]" -- stop at query or fragment ONLY. The old
  // "%[^? | ^#]" is a single scanset excluding '?', ' ', '|', '^', '#' (the
  // pipes/spaces/caret are LITERAL set members, not alternation), so a path
  // containing a space, '|' or '^' was silently truncated and the derived
  // search/hash offsets shifted.
  sscanf(tmp_path, "%[^?#]", pathname);
  const size_t pathname_len = strlen(pathname);
  data->pathname = pathname;

  char* tmp_path_new = strff(tmp_path, pathname_len);
  free(tmp_path);
  tmp_path = tmp_path_new;
  char* search = copy_until(tmp_path, "#");
  data->search = search;

  const size_t search_len = search ? strlen(search) : 0;
  free(tmp_path);

  if(search) {
    data->query = (search[0] == '?') ? copy_word(search + 1) : NULL;
  }

  tmp_path = strff(path, pathname_len + search_len);
  data->hash = copy_word(tmp_path);
  free(tmp_path);
  free(tmp_url);

  // [vws U5] Own the href now that the parse has fully succeeded -- done LAST so
  // this allocation does not perturb the OOM-injection test counts pinned to the
  // parse steps above. On OOM here, url_free reclaims everything built so far
  // (href is still NULL, which url_free tolerates).
  data->href = strdup(url);
  if (data->href == NULL) {
    url_free(data);
    return NULL;
  }

  return data;
}

bool
url_is_protocol (const char* str) {
  const unsigned count = sizeof(URL_SCHEMES) / sizeof(URL_SCHEMES[0]);

  for (unsigned i = 0; i < count; ++i) {
    if (0 == strcmp(URL_SCHEMES[i], str)) {
      return true;
    }
  }

  return false;
}

bool
url_is_ssh (const char* str) {
  if (0 == strcmp(str, "ssh") || 0 == strcmp(str, "git")) {
    return true;
  }
  return false;
}

char *
url_get_protocol (const char* url) {
  char *protocol = (char *) malloc(URL_PROTOCOL_MAX_LENGTH);
  if (!protocol) return NULL;

  // Bound the scanset to the buffer: the field width must leave room for the
  // NUL, so it is URL_PROTOCOL_MAX_LENGTH-1 (=31). Without it, a scheme prefix
  // longer than the buffer overflows the heap allocation.
  sscanf(url, "%31[^://]", protocol);
  if (url_is_protocol(protocol)) return protocol;

  free(protocol);
  return NULL;
}


char *
url_get_auth (const char* url) {
  char *protocol = url_get_protocol(url);
  if (!protocol) return NULL;
  const size_t l = strlen(protocol) + 3;
  free(protocol);
  return get_part(url, "%[^@]", l);
}

char *
url_get_hostname (const char* url) {
  size_t l = 3;
  char *protocol = url_get_protocol(url);
  if (!protocol) return NULL;
  char *tmp_protocol = strdup(protocol);
  char *auth = url_get_auth(url);

  if (auth) {
    l += strlen(auth) + 1; // add one @ symbol
    free(auth);
  }

  l += strlen(protocol);

  free(protocol);

  char * hostname = url_is_ssh(tmp_protocol)
    ? get_part(url, "%[^:]", l)
    : get_part(url, "%[^/]", l);
  free(tmp_protocol);
  return hostname;
}

char *
url_get_host (const char* url) {
  char *host = NULL;
  char *hostname = url_get_hostname(url);

  if (!hostname) return NULL;

  host = copy_until(hostname, ":");

  free(hostname);

  return host;
}

char *
url_get_pathname (const char* url) {
  char *path = url_get_path(url);
  char *pathname = NULL;

  if (!path) return NULL;

  pathname = copy_until(path, "?");

  free(path);

  return pathname;
}

char *
url_get_path (const char* url) {
  size_t l = 3;
  char *protocol = url_get_protocol(url);
  char *auth     = url_get_auth(url);
  char *hostname = url_get_hostname(url);


  // [vws U6] Free whatever DID resolve before the early return -- this arm
  // leaked auth/protocol/hostname. (Helper is unused by vws proper; guarded,
  // not removed.)
  if (!protocol || !hostname) {
    free(auth);
    free(protocol);
    free(hostname);
    return NULL;
  }

  const bool is_ssh = url_is_ssh(protocol);

  l += strlen(protocol) + strlen(hostname);

  if (auth) l+= strlen(auth) +1; // @ symbol

  char* tmp_path = (is_ssh)
    ? get_part(url, ":%s", l)
    : get_part(url, "/%s", l);

  // [vws U6] get_part returns NULL on no match (a URL with no path); the old
  // code ran strlen(NULL). Same cleanup as above.
  if (!tmp_path) {
    free(auth);
    free(protocol);
    free(hostname);
    return NULL;
  }

  char *path = (char *) malloc(strlen(tmp_path)+2);

  // [vws U6] raw malloc was unchecked; sprintf into NULL is UB.
  if (!path) {
    free(auth);
    free(protocol);
    free(hostname);
    free(tmp_path);
    return NULL;
  }

  if (is_ssh) {
    sprintf(path, "%s", tmp_path);
  } else {
    sprintf(path, "/%s", tmp_path);
  }

  free(auth);
  free(protocol);
  free(hostname);
  free(tmp_path);

  return path;
}

char *
url_get_search (const char* url) {
  char *path = url_get_path(url);
  char *pathname = url_get_pathname(url);

  // [vws U6] Guard BOTH results and free the one that succeeded: pathname can
  // be NULL independently of path (no-match sscanf), and strlen(pathname)
  // below crashed on it; the old `if (!path) return NULL` also leaked
  // pathname. (Helper is unused by vws proper; guarded, not removed.)
  if (!path || !pathname) {
    free(path);
    free(pathname);
    return NULL;
  }

  char *search = copy_until(path + strlen(pathname), "#");

  free(path);
  free(pathname);

  return search;
}

char *
url_get_query (const char* url) {
  char *search = url_get_search(url);
  char *query = NULL;
  if (!search) return NULL;

  if (search[0] == '?') query = copy_word(search + 1);
  free(search);
  return query;
}

char *
url_get_hash (const char* url) {
  char *path = url_get_path(url);
  if (!path) return NULL;

  char *pathname = url_get_pathname(url);
  if (!pathname) {
    free(path);
    return NULL;
  }
  
  char *search = url_get_search(url);

  const size_t pathname_len = strlen(pathname);
  // C-URL-1: url_get_search returns NULL when there is no search component
  // (e.g. "ws://host/path"); strlen(NULL) crashed. Guard it (free(search)
  // below is already NULL-safe).
  const size_t search_len   = search ? strlen(search) : 0;
  char *tmp_path = strff(path, pathname_len + search_len);

  char* hash = copy_word(tmp_path);
//  tmp_path = strrwd(tmp_path, pathname_len + search_len);
  free(tmp_path);
  free(pathname);
  free(path);
  free(search);

  return hash;
}

char *
url_get_port (const char* url) {
  char *port = NULL;
  char *hostname = url_get_hostname(url);
  char *host = url_get_host(url);
  // The old `if (!hostname) return NULL;` leaked host, and strlen(host) below
  // dereferenced NULL when url_get_host returned NULL. Guard both + free both.
  if (!hostname || !host) {
    free(hostname);
    free(host);
    return NULL;
  }

  port = copy_word(hostname + strlen(host) + 1);
  free(hostname);
  free(host);
  return port;
}

void
url_inspect (char* url) {
  // url_inspect leaked the parsed struct by construction (url_data_inspect
  // only prints). Keep the public helper (defer any delete to the canonical
  // upstream merge) but free what we parse.
  url_data_t* data = url_parse(url);
  url_data_inspect(data);
  url_free(data);
}


#define PRINT_MEMBER(member)  do{ \
	if(data->member) \
		printf("    ." #member ": \"%s\"\n", data->member);  \
	else   \
		printf("    ." #member ": (NULL)\n");  \
	}while(0)

void
url_data_inspect (const url_data_t* data) {
  printf("#url =>\n");
  PRINT_MEMBER(href);
  PRINT_MEMBER(protocol);
  PRINT_MEMBER(host);
  PRINT_MEMBER(auth);
  PRINT_MEMBER(hostname);
  PRINT_MEMBER(pathname);
  PRINT_MEMBER(search);
  PRINT_MEMBER(path);
  PRINT_MEMBER(hash);
  PRINT_MEMBER(query);
  PRINT_MEMBER(port);
}

void
url_free (url_data_t *data) {
  if (!data) return;
  free(data->href);         // [vws U5] href is now owned (strdup'd in url_parse)
  free(data->auth);
  free(data->protocol);
  free(data->hostname);
  free(data->host);
  free(data->pathname);
  free(data->path);
  free(data->hash);
  free(data->port);
  free(data->search);
  free(data->query);
  free(data);
}
