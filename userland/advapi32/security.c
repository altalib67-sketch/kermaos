/*
 * security.c — advapi32's security API.
 *
 * Tokens and object security are real: the kernel keeps a token per
 * local account (S-1-5-21-…-<RID>, member of Users; an administrator's
 * normal token has Administrators only for denying, its elevated one has
 * it enabled), LogonUser checks an account's password for its token, a
 * thread can impersonate another token, restricted tokens can be made,
 * and named kernel objects keep the security descriptor they were created
 * with and check it when they are opened.  Files and directories on drive
 * C: keep descriptors too (inherited from their folders), checked the same
 * way when they are opened, deleted or renamed.
 */

#define NOVA_BUILD_ADVAPI32
#include <winternl.h>
#include "advapi32.h"

NTSYSAPI NTSTATUS NTAPI NtAccessCheck(PSECURITY_DESCRIPTOR sd, HANDLE token, ACCESS_MASK want, PGENERIC_MAPPING map,
                                      PPRIVILEGE_SET privs, PULONG privs_len, PACCESS_MASK granted, NTSTATUS *status);
NTSYSAPI NTSTATUS NTAPI NtOpenProcessToken(HANDLE p, ACCESS_MASK access, PHANDLE token);
NTSYSAPI NTSTATUS NTAPI NtOpenThreadToken(HANDLE t, ACCESS_MASK access, BOOLEAN self, PHANDLE token);
NTSYSAPI NTSTATUS NTAPI NtOpenThreadTokenEx(HANDLE t, ACCESS_MASK access, BOOLEAN self, ULONG attrs, PHANDLE token);
NTSYSAPI NTSTATUS NTAPI NtDuplicateToken(HANDLE t, ACCESS_MASK access, POBJECT_ATTRIBUTES oa, BOOLEAN effective, TOKEN_TYPE type, PHANDLE out);
NTSYSAPI NTSTATUS NTAPI NtFilterToken(HANDLE t, ULONG flags, PTOKEN_GROUPS disable, PTOKEN_PRIVILEGES del, PTOKEN_GROUPS restrict_sids, PHANDLE out);
NTSYSAPI NTSTATUS NTAPI NtQueryInformationToken(HANDLE t, ULONG cls, PVOID buf, ULONG n, PULONG ret);
NTSYSAPI NTSTATUS NTAPI NtImpersonateAnonymousToken(HANDLE thread);
NTSYSAPI NTSTATUS NTAPI NtQuerySecurityObject(HANDLE h, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd, ULONG len, PULONG need);
NTSYSAPI NTSTATUS NTAPI NtSetSecurityObject(HANDLE h, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd);
NTSYSAPI BOOLEAN NTAPI RtlDosPathNameToNtPathName_U(PCWSTR dos, PUNICODE_STRING nt, PWSTR *part, PVOID rel);
NTSYSAPI VOID NTAPI RtlFreeUnicodeString(PUNICODE_STRING s);
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);

static const BYTE g_user_sid[] = {                      /* S-1-5-21-1000-2000-3000-1001 */
    1, 5, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 0xE8, 3, 0, 0, 0xD0, 7, 0, 0, 0xB8, 0x0B, 0, 0, 0xE9, 3, 0, 0 };
static const BYTE g_users_sid[] = { 1, 2, 0, 0, 0, 0, 0, 5, 0x20, 0, 0, 0, 0x21, 2, 0, 0 };     /* S-1-5-32-545 */
static const BYTE g_admins_sid[] = { 1, 2, 0, 0, 0, 0, 0, 5, 0x20, 0, 0, 0, 0x20, 2, 0, 0 };    /* S-1-5-32-544 */
static const BYTE g_everyone_sid[] = { 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 };                    /* S-1-1-0 */
static const BYTE g_auth_users_sid[] = { 1, 1, 0, 0, 0, 0, 0, 5, 11, 0, 0, 0 };                 /* S-1-5-11 */
static const BYTE g_interactive_sid[] = { 1, 1, 0, 0, 0, 0, 0, 5, 4, 0, 0, 0 };                 /* S-1-5-4 */
static const BYTE g_medium_il_sid[] = { 1, 1, 0, 0, 0, 0, 0, 16, 0, 0x20, 0, 0 };               /* S-1-16-8192 */
static const BYTE g_system_sid[] = { 1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0 };                     /* S-1-5-18 */

/* -----------------------------------------------------------------------
 * Local accounts (the kernel's, NtNovaAccount: kernel/um/um_accounts.c)
 * ----------------------------------------------------------------------- */
static BOOL account_call(ULONG op, ULONG rid, const char *name, const char *pw, NOVA_ACCOUNT *out)
{
    NOVA_ACCOUNT_REQUEST rq;
    memset(&rq, 0, sizeof(rq));
    rq.Rid = rid;
    for (int i = 0; name && name[i] && i < 20; i++) rq.Name[i] = name[i];
    for (int i = 0; pw && pw[i] && i < 256; i++) rq.Password[i] = pw[i];
    ULONG got = 0;
    NTSTATUS st = NtNovaAccount(op, &rq, sizeof(rq), out, out ? sizeof(*out) : 0, &got);
    memset(&rq, 0, sizeof(rq));
    if (st) { SetLastError(RtlNtStatusToDosError(st)); return FALSE; }
    return TRUE;
}

/* A local account's SID: the machine domain's (S-1-5-21-1000-2000-3000) and its RID */
static void account_sid(ULONG rid, BYTE sid[28])
{
    memcpy(sid, g_user_sid, 24);
    memcpy(sid + 24, &rid, 4);
}
static ULONG account_rid(PSID sid)
{
    const BYTE *s = sid;
    if (!s || s[1] != 5 || memcmp(s, g_user_sid, 24)) return 0;
    ULONG rid;
    memcpy(&rid, s + 24, 4);
    return rid >= 1000 ? rid : 0;
}

/* The account the calling thread runs as (its impersonation token, else
 * its process's): its RID, or 0 */
static ULONG token_rid(HANDLE token)
{
    HANDLE t = token;
    if (!t && NtOpenThreadToken((HANDLE)(LONG_PTR)-2, TOKEN_QUERY, TRUE, &t) && NtOpenProcessToken((HANDLE)(LONG_PTR)-1, TOKEN_QUERY, &t))
        return 0;
    ULONG_PTR buf[16];
    ULONG got;
    NTSTATUS st = NtQueryInformationToken(t, 1 /* TokenUser */, buf, sizeof(buf), &got);
    if (t != token) NtClose(t);
    return st ? 0 : account_rid(*(PSID *)buf);
}

/* -----------------------------------------------------------------------
 * SIDs
 * ----------------------------------------------------------------------- */
WINADVAPI BOOL WINAPI IsValidSid(PSID sid)
{
    const SID *s = sid;
    return s && s->Revision == 1 && s->SubAuthorityCount <= 15;
}

WINADVAPI DWORD WINAPI GetLengthSid(PSID sid) { return IsValidSid(sid) ? 8 + 4u * ((SID *)sid)->SubAuthorityCount : 0; }

WINADVAPI BOOL WINAPI EqualSid(PSID a, PSID b)
{
    if (!IsValidSid(a) || !IsValidSid(b)) return FALSE;
    DWORD n = GetLengthSid(a);
    if (n != GetLengthSid(b)) { SetLastError(0); return FALSE; }
    const BYTE *x = a, *y = b;
    for (DWORD i = 0; i < n; i++) if (x[i] != y[i]) { SetLastError(0); return FALSE; }
    return TRUE;
}

WINADVAPI BOOL WINAPI EqualPrefixSid(PSID a, PSID b)
{
    const SID *x = a, *y = b;
    if (!IsValidSid(a) || !IsValidSid(b) || x->SubAuthorityCount != y->SubAuthorityCount || !x->SubAuthorityCount) return FALSE;
    return !memcmp_(a, b, 8 + 4u * (x->SubAuthorityCount - 1));
}

WINADVAPI BOOL WINAPI CopySid(DWORD n, PSID dst, PSID src)
{
    DWORD len = GetLengthSid(src);
    if (!len) { SetLastError(ERROR_INVALID_SID); return FALSE; }
    if (n < len) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(dst, src, len);
    return TRUE;
}

WINADVAPI BOOL WINAPI InitializeSid(PSID sid, PSID_IDENTIFIER_AUTHORITY a, BYTE n)
{
    SID *s = sid;
    if (n > 15) return FALSE;
    s->Revision = 1;
    s->SubAuthorityCount = n;
    s->IdentifierAuthority = *a;
    memset(s->SubAuthority, 0, 4u * n);
    return TRUE;
}

WINADVAPI BOOL WINAPI AllocateAndInitializeSid(PSID_IDENTIFIER_AUTHORITY a, BYTE n, DWORD s0, DWORD s1, DWORD s2, DWORD s3,
                                               DWORD s4, DWORD s5, DWORD s6, DWORD s7, PSID *out)
{
    if (n > 8) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    SID *s = LocalAlloc(LMEM_ZEROINIT, 8 + 4u * n);
    if (!s) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    InitializeSid(s, a, n);
    DWORD v[8] = { s0, s1, s2, s3, s4, s5, s6, s7 };
    for (int i = 0; i < n; i++) s->SubAuthority[i] = v[i];
    *out = s;
    return TRUE;
}

WINADVAPI PVOID WINAPI FreeSid(PSID sid) { LocalFree(sid); return 0; }
WINADVAPI PSID_IDENTIFIER_AUTHORITY WINAPI GetSidIdentifierAuthority(PSID sid) { return &((SID *)sid)->IdentifierAuthority; }
WINADVAPI PDWORD WINAPI GetSidSubAuthority(PSID sid, DWORD i) { return &((SID *)sid)->SubAuthority[i]; }
WINADVAPI PUCHAR WINAPI GetSidSubAuthorityCount(PSID sid) { return &((SID *)sid)->SubAuthorityCount; }
WINADVAPI DWORD WINAPI GetSidLengthRequired(UCHAR n) { return 8 + 4u * n; }

/* "S-1-5-21-..." */
static int sid_to_string(PSID sid, char *out, int cap)
{
    const SID *s = sid;
    if (!IsValidSid(sid) || cap < 200) return 0;
    ULONGLONG auth = 0;
    for (int i = 0; i < 6; i++) auth = auth << 8 | s->IdentifierAuthority.Value[i];
    int o = 0;
    out[o++] = 'S'; out[o++] = '-'; out[o++] = '1';
    ULONGLONG parts[16];
    int np = 0;
    parts[np++] = auth;
    for (int i = 0; i < s->SubAuthorityCount; i++) parts[np++] = s->SubAuthority[i];
    for (int i = 0; i < np; i++) {
        char t[24];
        int k = 0;
        ULONGLONG v = parts[i];
        do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        out[o++] = '-';
        while (k) out[o++] = t[--k];
    }
    out[o] = 0;
    return o;
}

WINADVAPI BOOL WINAPI ConvertSidToStringSidA(PSID sid, LPSTR *out)
{
    char s[200];
    int n = sid_to_string(sid, s, sizeof(s));
    if (!n) { SetLastError(ERROR_INVALID_SID); return FALSE; }
    *out = LocalAlloc(0, (SIZE_T)n + 1);
    if (!*out) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    memcpy(*out, s, (SIZE_T)n + 1);
    return TRUE;
}

WINADVAPI BOOL WINAPI ConvertSidToStringSidW(PSID sid, LPWSTR *out)
{
    char s[200];
    int n = sid_to_string(sid, s, sizeof(s));
    if (!n) { SetLastError(ERROR_INVALID_SID); return FALSE; }
    *out = LocalAlloc(0, 2 * ((SIZE_T)n + 1));
    if (!*out) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    for (int i = 0; i <= n; i++) (*out)[i] = (WCHAR)s[i];
    return TRUE;
}

/* SDDL's SID strings (two letters for the well-known accounts) */
static const struct { char abbr[3]; const char *sid; } g_sid_aliases[] = {
    { "WD", "S-1-1-0" },      { "CO", "S-1-3-0" },      { "CG", "S-1-3-1" },      { "OW", "S-1-3-4" },
    { "NU", "S-1-5-2" },      { "IU", "S-1-5-4" },      { "SU", "S-1-5-6" },      { "AN", "S-1-5-7" },
    { "ED", "S-1-5-9" },      { "PS", "S-1-5-10" },     { "AU", "S-1-5-11" },     { "RC", "S-1-5-12" },
    { "SY", "S-1-5-18" },     { "LS", "S-1-5-19" },     { "NS", "S-1-5-20" },     { "WR", "S-1-5-33" },
    { "BA", "S-1-5-32-544" }, { "BU", "S-1-5-32-545" }, { "BG", "S-1-5-32-546" }, { "PU", "S-1-5-32-547" },
    { "AO", "S-1-5-32-548" }, { "SO", "S-1-5-32-549" }, { "PO", "S-1-5-32-550" }, { "BO", "S-1-5-32-551" },
    { "RE", "S-1-5-32-552" }, { "RU", "S-1-5-32-554" }, { "RD", "S-1-5-32-555" }, { "NO", "S-1-5-32-556" },
    { "MU", "S-1-5-32-558" }, { "LU", "S-1-5-32-559" }, { "IS", "S-1-5-32-568" }, { "CY", "S-1-5-32-569" },
    { "ER", "S-1-5-32-573" }, { "AC", "S-1-15-2-1" },   { "LW", "S-1-16-4096" },  { "ME", "S-1-16-8192" },
    { "MP", "S-1-16-8448" },  { "HI", "S-1-16-12288" }, { "SI", "S-1-16-16384" },
    { "LA", "S-1-5-21-1000-2000-3000-500" }, { "LG", "S-1-5-21-1000-2000-3000-501" },
};

/* The two-letter SDDL name of @sid, or NULL */
const char *sid_alias(PSID sid)
{
    char str[200];
    if (!sid_to_string(sid, str, sizeof(str))) return 0;
    for (unsigned i = 0; i < sizeof(g_sid_aliases) / sizeof(g_sid_aliases[0]); i++) {
        const char *a = g_sid_aliases[i].sid, *b = str;
        while (*a && *a == *b) { a++; b++; }
        if (!*a && !*b) return g_sid_aliases[i].abbr;
    }
    return 0;
}

int sid_string(PSID sid, char *out, int cap) { return sid_to_string(sid, out, cap); }

/* "S-1-5-..." or an SDDL alias as a LocalAlloc'd SID */
BOOL sid_from_string(const char *s, PSID *out)
{
    for (unsigned i = 0; i < sizeof(g_sid_aliases) / sizeof(g_sid_aliases[0]); i++)
        if ((s[0] & ~0x20) == g_sid_aliases[i].abbr[0] && (s[1] & ~0x20) == g_sid_aliases[i].abbr[1] && !s[2])
            return sid_from_string(g_sid_aliases[i].sid, out);
    if ((s[0] | 0x20) != 's' || s[1] != '-' || s[2] != '1' || s[3] != '-') { SetLastError(ERROR_INVALID_SID); return FALSE; }
    ULONGLONG v[17];
    int n = 0;
    for (const char *p = s + 4; *p && n < 17; ) {
        ULONGLONG x = 0;
        if (*p < '0' || *p > '9') { SetLastError(ERROR_INVALID_SID); return FALSE; }
        while (*p >= '0' && *p <= '9') x = x * 10 + (ULONGLONG)(*p++ - '0');
        v[n++] = x;
        if (*p == '-') p++;
        else if (*p) { SetLastError(ERROR_INVALID_SID); return FALSE; }
    }
    if (n < 1 || n > 16) { SetLastError(ERROR_INVALID_SID); return FALSE; }
    SID *sid = LocalAlloc(LMEM_ZEROINIT, 8 + 4u * (DWORD)(n - 1));
    if (!sid) return FALSE;
    sid->Revision = 1;
    sid->SubAuthorityCount = (BYTE)(n - 1);
    for (int i = 0; i < 6; i++) sid->IdentifierAuthority.Value[i] = (BYTE)(v[0] >> (8 * (5 - i)));
    for (int i = 1; i < n; i++) sid->SubAuthority[i - 1] = (DWORD)v[i];
    *out = sid;
    return TRUE;
}

WINADVAPI BOOL WINAPI ConvertStringSidToSidA(LPCSTR s, PSID *out)
{
    if (!s || !out) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!sid_from_string(s, out)) return FALSE;
    SetLastError(ERROR_SUCCESS);            /* Windows clears it; some callers test GetLastError alone */
    return TRUE;
}

WINADVAPI BOOL WINAPI ConvertStringSidToSidW(LPCWSTR s, PSID *out)
{
    char a[200];
    int i = 0;
    if (!s || !out) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    for (; s[i] && i < 199; i++) a[i] = (char)s[i];
    a[i] = 0;
    return ConvertStringSidToSidA(a, out);
}

/* The accounts well-known SIDs name (LookupAccountSid) */
static const struct { const char *sid, *domain, *name; SID_NAME_USE use; } g_accounts[] = {
    { "S-1-0-0",      "",             "NULL SID",            SidTypeWellKnownGroup },
    { "S-1-1-0",      "",             "Everyone",            SidTypeWellKnownGroup },
    { "S-1-2-0",      "",             "LOCAL",               SidTypeWellKnownGroup },
    { "S-1-3-0",      "",             "CREATOR OWNER",       SidTypeWellKnownGroup },
    { "S-1-3-1",      "",             "CREATOR GROUP",       SidTypeWellKnownGroup },
    { "S-1-5-1",      "NT AUTHORITY", "DIALUP",              SidTypeWellKnownGroup },
    { "S-1-5-2",      "NT AUTHORITY", "NETWORK",             SidTypeWellKnownGroup },
    { "S-1-5-3",      "NT AUTHORITY", "BATCH",               SidTypeWellKnownGroup },
    { "S-1-5-4",      "NT AUTHORITY", "INTERACTIVE",         SidTypeWellKnownGroup },
    { "S-1-5-6",      "NT AUTHORITY", "SERVICE",             SidTypeWellKnownGroup },
    { "S-1-5-7",      "NT AUTHORITY", "ANONYMOUS LOGON",     SidTypeWellKnownGroup },
    { "S-1-5-10",     "NT AUTHORITY", "SELF",                SidTypeWellKnownGroup },
    { "S-1-5-11",     "NT AUTHORITY", "Authenticated Users", SidTypeWellKnownGroup },
    { "S-1-5-13",     "NT AUTHORITY", "TERMINAL SERVER USER", SidTypeWellKnownGroup },
    { "S-1-5-18",     "NT AUTHORITY", "SYSTEM",              SidTypeWellKnownGroup },
    { "S-1-5-19",     "NT AUTHORITY", "LOCAL SERVICE",       SidTypeWellKnownGroup },
    { "S-1-5-20",     "NT AUTHORITY", "NETWORK SERVICE",     SidTypeWellKnownGroup },
    { "S-1-5-32",     "BUILTIN",      "BUILTIN",             SidTypeDomain },
    { "S-1-5-32-544", "BUILTIN",      "Administrators",      SidTypeAlias },
    { "S-1-5-32-545", "BUILTIN",      "Users",               SidTypeAlias },
    { "S-1-5-32-546", "BUILTIN",      "Guests",              SidTypeAlias },
    { "S-1-5-32-547", "BUILTIN",      "Power Users",         SidTypeAlias },
    { "S-1-5-32-551", "BUILTIN",      "Backup Operators",    SidTypeAlias },
    { "S-1-5-32-555", "BUILTIN",      "Remote Desktop Users", SidTypeAlias },
    { "S-1-5-32-556", "BUILTIN",      "Network Configuration Operators", SidTypeAlias },
    { "S-1-5-32-558", "BUILTIN",      "Performance Monitor Users", SidTypeAlias },
    { "S-1-5-32-559", "BUILTIN",      "Performance Log Users", SidTypeAlias },
    { "S-1-16-8192",  "Mandatory Label", "Medium Mandatory Level", SidTypeLabel },
    { "S-1-16-12288", "Mandatory Label", "High Mandatory Level", SidTypeLabel },
    { "S-1-16-16384", "Mandatory Label", "System Mandatory Level", SidTypeLabel },
};

/* well-known SID types (WELL_KNOWN_SID_TYPE) */
/* WELL_KNOWN_SID_TYPE: identifier authority and sub-authorities; dom marks
 * the ones relative to a domain SID (the machine's when none is given) */
static const struct { BYTE type, auth, dom, n; DWORD sub[2]; } g_known[] = {
    {  0,  0, 0, 1, { 0 } },      {  1,  1, 0, 1, { 0 } },      {  2,  2, 0, 1, { 0 } },
    {  3,  3, 0, 1, { 0 } },      {  4,  3, 0, 1, { 1 } },      {  5,  3, 0, 1, { 2 } },
    {  6,  3, 0, 1, { 3 } },      {  7,  5, 0, 0, { 0 } },      {  8,  5, 0, 1, { 1 } },
    {  9,  5, 0, 1, { 2 } },      { 10,  5, 0, 1, { 3 } },      { 11,  5, 0, 1, { 4 } },
    { 12,  5, 0, 1, { 6 } },      { 13,  5, 0, 1, { 7 } },      { 14,  5, 0, 1, { 8 } },
    { 15,  5, 0, 1, { 9 } },      { 16,  5, 0, 1, { 10 } },     { 17,  5, 0, 1, { 11 } },
    { 18,  5, 0, 1, { 12 } },     { 19,  5, 0, 1, { 13 } },     { 20,  5, 0, 1, { 14 } },
    { 21,  5, 0, 1, { 5 } },      { 22,  5, 0, 1, { 18 } },     { 23,  5, 0, 1, { 19 } },
    { 24,  5, 0, 1, { 20 } },     { 25,  5, 0, 1, { 32 } },
    { 26,  5, 0, 2, { 32, 544 } }, { 27, 5, 0, 2, { 32, 545 } }, { 28, 5, 0, 2, { 32, 546 } },
    { 29,  5, 0, 2, { 32, 547 } }, { 30, 5, 0, 2, { 32, 548 } }, { 31, 5, 0, 2, { 32, 549 } },
    { 32,  5, 0, 2, { 32, 550 } }, { 33, 5, 0, 2, { 32, 551 } }, { 34, 5, 0, 2, { 32, 552 } },
    { 35,  5, 0, 2, { 32, 554 } }, { 36, 5, 0, 2, { 32, 555 } }, { 37, 5, 0, 2, { 32, 556 } },
    { 38,  5, 1, 1, { 500 } },    { 39,  5, 1, 1, { 501 } },    { 40,  5, 1, 1, { 502 } },
    { 41,  5, 1, 1, { 512 } },    { 42,  5, 1, 1, { 513 } },    { 43,  5, 1, 1, { 514 } },
    { 44,  5, 1, 1, { 515 } },    { 45,  5, 1, 1, { 516 } },    { 46,  5, 1, 1, { 517 } },
    { 47,  5, 1, 1, { 518 } },    { 48,  5, 1, 1, { 519 } },    { 49,  5, 1, 1, { 520 } },
    { 50,  5, 1, 1, { 553 } },    { 51,  5, 0, 2, { 64, 10 } }, { 52,  5, 0, 2, { 64, 21 } },
    { 53,  5, 0, 2, { 64, 14 } }, { 54,  5, 0, 1, { 15 } },     { 55,  5, 0, 1, { 1000 } },
    { 56,  5, 0, 2, { 32, 557 } }, { 57, 5, 0, 2, { 32, 558 } }, { 58, 5, 0, 2, { 32, 559 } },
    { 59,  5, 0, 2, { 32, 560 } }, { 60, 5, 0, 2, { 32, 561 } }, { 61, 5, 0, 2, { 32, 562 } },
    { 62,  5, 0, 2, { 32, 568 } }, { 63, 5, 0, 1, { 17 } },     { 64,  5, 0, 2, { 32, 569 } },
    { 65, 16, 0, 1, { 0 } },      { 66, 16, 0, 1, { 4096 } },   { 67, 16, 0, 1, { 8192 } },
    { 68, 16, 0, 1, { 12288 } },  { 69, 16, 0, 1, { 16384 } },  { 70,  5, 0, 1, { 33 } },
    { 71,  3, 0, 1, { 4 } },      { 72,  5, 1, 1, { 571 } },    { 73,  5, 1, 1, { 572 } },
    { 74,  5, 1, 1, { 498 } },    { 75,  5, 1, 1, { 521 } },    { 76,  5, 0, 2, { 32, 573 } },
    { 77,  5, 1, 1, { 498 } },    { 78,  5, 0, 2, { 32, 574 } }, { 79, 16, 0, 1, { 8448 } },
    { 80,  2, 0, 1, { 0 } },      { 81,  2, 0, 1, { 1 } },      { 82,  5, 0, 2, { 65, 1 } },
    { 83, 15, 0, 1, { 2 } },      { 84, 15, 0, 2, { 2, 1 } },   { 85, 15, 0, 2, { 3, 1 } },
    { 86, 15, 0, 2, { 3, 2 } },   { 87, 15, 0, 2, { 3, 3 } },   { 88, 15, 0, 2, { 3, 4 } },
    { 89, 15, 0, 2, { 3, 5 } },   { 90, 15, 0, 2, { 3, 6 } },   { 91, 15, 0, 2, { 3, 7 } },
    { 92, 15, 0, 2, { 3, 9 } },   { 93, 15, 0, 2, { 3, 8 } },   { 94, 15, 0, 2, { 3, 10 } },
};

WINADVAPI BOOL WINAPI CreateWellKnownSid(int type, PSID domain, PSID out, DWORD *n)
{
    static const BYTE machine[] = { 1, 4, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 0xE8, 3, 0, 0, 0xD0, 7, 0, 0, 0xB8, 0x0B, 0, 0 };
    int k = -1;
    for (int i = 0; i < (int)(sizeof(g_known) / sizeof(g_known[0])); i++) if (g_known[i].type == type) k = i;
    if (k < 0 || !n) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    BYTE sid[SECURITY_MAX_SID_SIZE];
    memset(sid, 0, sizeof(sid));
    sid[0] = 1;
    if (g_known[k].dom) {                               /* the domain's SID, then the RID */
        const BYTE *d = domain ? (const BYTE *)domain : machine;
        if (!IsValidSid((PSID)d) || d[1] > 14) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        memcpy(sid, d, GetLengthSid((PSID)d));
    } else {
        sid[7] = g_known[k].auth;
    }
    for (int i = 0; i < g_known[k].n; i++) memcpy(sid + 8 + 4 * sid[1]++, &g_known[k].sub[i], 4);
    DWORD len = 8 + 4u * sid[1];
    if (!out || *n < len) { *n = len; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(out, sid, len);
    *n = len;
    return TRUE;
}

WINADVAPI BOOL WINAPI IsWellKnownSid(PSID sid, int type)
{
    BYTE buf[SECURITY_MAX_SID_SIZE];
    DWORD n = sizeof(buf);
    return CreateWellKnownSid(type, 0, buf, &n) && EqualSid(sid, buf);
}

static const char *account_of(PSID sid, const char **domain, SID_NAME_USE *use)
{
    if (!sid || !IsValidSid(sid)) return 0;
    static NOVA_ACCOUNT a;                     /* (the name points into it) */
    ULONG rid = account_rid(sid);
    if (rid && account_call(NOVA_ACCOUNT_GET, rid, 0, 0, &a)) { *domain = "KANDAKA"; *use = SidTypeUser; return a.Name; }
    static const BYTE domain_sid[] = { 1, 4, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 0xE8, 3, 0, 0, 0xD0, 7, 0, 0, 0xB8, 0x0B, 0, 0 };
    if (EqualSid(sid, (PSID)domain_sid)) { *domain = "KANDAKA"; *use = SidTypeDomain; return "KANDAKA"; }
    char str[200];
    if (!sid_to_string(sid, str, sizeof(str))) return 0;
    for (unsigned i = 0; i < sizeof(g_accounts) / sizeof(g_accounts[0]); i++) {
        const char *a = g_accounts[i].sid, *b = str;
        while (*a && *a == *b) { a++; b++; }
        if (*a || *b) continue;
        *domain = g_accounts[i].domain;
        *use = g_accounts[i].use;
        return g_accounts[i].name;
    }
    return 0;
}

WINADVAPI BOOL WINAPI LookupAccountSidA(LPCSTR sys, PSID sid, LPSTR name, LPDWORD nn, LPSTR dom, LPDWORD nd, PSID_NAME_USE use)
{
    (void)sys;
    const char *d;
    SID_NAME_USE u;
    const char *n = account_of(sid, &d, &u);
    if (!n) { SetLastError(1332 /* ERROR_NONE_MAPPED */); return FALSE; }
    DWORD ln = (DWORD)strlen_(n), ld = (DWORD)strlen_(d);
    if (*nn <= ln || *nd <= ld || !name || !dom) { *nn = ln + 1; *nd = ld + 1; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(name, n, ln + 1);
    memcpy(dom, d, ld + 1);
    *nn = ln; *nd = ld;
    if (use) *use = u;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

WINADVAPI BOOL WINAPI LookupAccountSidW(LPCWSTR sys, PSID sid, LPWSTR name, LPDWORD nn, LPWSTR dom, LPDWORD nd, PSID_NAME_USE use)
{
    (void)sys;
    const char *d;
    SID_NAME_USE u;
    const char *n = account_of(sid, &d, &u);
    if (!n) { SetLastError(1332); return FALSE; }
    DWORD ln = (DWORD)strlen_(n), ld = (DWORD)strlen_(d);
    if (*nn <= ln || *nd <= ld || !name || !dom) { *nn = ln + 1; *nd = ld + 1; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    for (DWORD i = 0; i <= ln; i++) name[i] = (WCHAR)(BYTE)n[i];
    for (DWORD i = 0; i <= ld; i++) dom[i] = (WCHAR)(BYTE)d[i];
    *nn = ln; *nd = ld;
    if (use) *use = u;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static int ieq_n(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y) return 0;
    }
    return 1;
}
static int ieq_s(const char *a, size_t n, const char *b) { return strlen_(b) == n && ieq_n(a, b, n); }

/* The account @name names ("name" or "DOMAIN\name", any case): its SID
 * (pointing into a table), domain and kind; NULL if there is none */
static const BYTE *account_named(const char *name, const char **domain, SID_NAME_USE *use)
{
    static const BYTE domain_sid[] = { 1, 4, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 0xE8, 3, 0, 0, 0xD0, 7, 0, 0, 0xB8, 0x0B, 0, 0 };
    static BYTE known[sizeof(g_accounts) / sizeof(g_accounts[0])][SECURITY_MAX_SID_SIZE];
    const char *slash = name, *n = name;
    for (const char *p = name; *p; p++) if (*p == '\\') slash = p;
    size_t dl = 0;
    if (*slash == '\\') { dl = (size_t)(slash - name); n = slash + 1; }
    size_t nl = strlen_(n);
    if (!nl) return 0;
    char pc[64];
    DWORD pcn = sizeof(pc);
    if (!GetComputerNameA(pc, &pcn)) pc[0] = 0;
    BOOL here = !dl || ieq_s(name, dl, "KANDAKA") || ieq_s(name, dl, pc) || ieq_s(name, dl, ".");   /* (this machine) */
    static BYTE user[28];                      /* (the account's SID, returned) */
    NOVA_ACCOUNT a;
    char one[21];
    if (here && nl <= 20) {
        memcpy(one, n, nl);
        one[nl] = 0;
        if (account_call(NOVA_ACCOUNT_FIND, 0, one, 0, &a)) { account_sid(a.Rid, user); *domain = "KANDAKA"; *use = SidTypeUser; return user; }
    }
    if (!dl && (ieq_s(n, nl, "KANDAKA") || ieq_s(n, nl, pc))) { *domain = "KANDAKA"; *use = SidTypeDomain; return domain_sid; }
    for (unsigned i = 0; i < sizeof(g_accounts) / sizeof(g_accounts[0]); i++) {
        if (!ieq_s(n, nl, g_accounts[i].name)) continue;
        if (dl && !ieq_s(name, dl, g_accounts[i].domain)) continue;
        PSID sid;
        if (!known[i][0]) {
            if (!sid_from_string(g_accounts[i].sid, &sid)) return 0;
            memcpy(known[i], sid, GetLengthSid(sid));
            LocalFree(sid);
        }
        *domain = g_accounts[i].domain;
        *use = g_accounts[i].use;
        return known[i];
    }
    return 0;
}

/* LookupAccountName on UTF-8 @name; the domain is written as @wide */
static BOOL lookup_name(const char *name, PSID sid, LPDWORD ns, void *dom, LPDWORD nd, PSID_NAME_USE use, BOOL wide)
{
    const char *d;
    SID_NAME_USE u;
    const BYTE *s = name ? account_named(name, &d, &u) : 0;
    if (!s) { SetLastError(1332 /* ERROR_NONE_MAPPED */); return FALSE; }
    DWORD len = GetLengthSid((PSID)s), ld = (DWORD)strlen_(d);
    if (!ns || !nd) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!sid || *ns < len || !dom || *nd <= ld) { *ns = len; *nd = ld + 1; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(sid, s, len);
    for (DWORD i = 0; i <= ld; i++) {
        if (wide) ((WCHAR *)dom)[i] = (WCHAR)(BYTE)d[i];
        else ((char *)dom)[i] = d[i];
    }
    *ns = len; *nd = ld;
    if (use) *use = u;
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

WINADVAPI BOOL WINAPI LookupAccountNameW(LPCWSTR sys, LPCWSTR name, PSID sid, LPDWORD ns, LPWSTR dom, LPDWORD nd, PSID_NAME_USE use)
{
    (void)sys;
    char a[256];
    if (name && !WideCharToMultiByte(CP_UTF8, 0, name, -1, a, sizeof(a), 0, 0)) { SetLastError(1332); return FALSE; }
    return lookup_name(name ? a : 0, sid, ns, dom, nd, use, TRUE);
}

WINADVAPI BOOL WINAPI LookupAccountNameA(LPCSTR sys, LPCSTR name, PSID sid, LPDWORD ns, LPSTR dom, LPDWORD nd, PSID_NAME_USE use)
{
    (void)sys;
    return lookup_name(name, sid, ns, dom, nd, use, FALSE);
}

/* -----------------------------------------------------------------------
 * Tokens: kernel objects (NtOpenProcessToken and friends).  A process runs
 * with the token of the program that started it; a thread can impersonate
 * another (an impersonation token) and access checks use that.
 * ----------------------------------------------------------------------- */
static BOOL nt_ok(NTSTATUS s)
{
    if (NT_SUCCESS(s)) return TRUE;
    SetLastError(RtlNtStatusToDosError(s));
    return FALSE;
}

WINADVAPI BOOL WINAPI OpenProcessToken(HANDLE p, DWORD access, PHANDLE token)
{
    return nt_ok(NtOpenProcessToken(p, access, token));
}

WINADVAPI BOOL WINAPI OpenThreadToken(HANDLE t, DWORD access, BOOL self, PHANDLE token)
{
    return nt_ok(NtOpenThreadToken(t, access, (BOOLEAN)self, token));   /* ERROR_NO_TOKEN: not impersonating */
}

WINADVAPI BOOL WINAPI OpenThreadTokenEx(HANDLE t, DWORD access, BOOL self, DWORD attr, PHANDLE token)
{
    return nt_ok(NtOpenThreadTokenEx(t, access, (BOOLEAN)self, attr, token));
}

WINADVAPI BOOL WINAPI DuplicateTokenEx(HANDLE t, DWORD access, LPSECURITY_ATTRIBUTES sa, SECURITY_IMPERSONATION_LEVEL l, int type, PHANDLE out)
{
    SECURITY_QUALITY_OF_SERVICE qos = { sizeof(qos), l, 0, FALSE };
    OBJECT_ATTRIBUTES oa;
    memset(&oa, 0, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.Attributes = sa && sa->bInheritHandle ? OBJ_INHERIT : 0;
    oa.SecurityDescriptor = sa ? sa->lpSecurityDescriptor : 0;
    oa.SecurityQualityOfService = &qos;
    return nt_ok(NtDuplicateToken(t, access, &oa, FALSE, (TOKEN_TYPE)type, out));
}

WINADVAPI BOOL WINAPI DuplicateToken(HANDLE t, SECURITY_IMPERSONATION_LEVEL l, PHANDLE out)
{
    return DuplicateTokenEx(t, TOKEN_IMPERSONATE | TOKEN_QUERY, 0, l, TokenImpersonation, out);
}

WINADVAPI BOOL WINAPI GetTokenInformation(HANDLE token, TOKEN_INFORMATION_CLASS c, LPVOID buf, DWORD n, PDWORD ret)
{
    ULONG got = 0;
    NTSTATUS s = NtQueryInformationToken(token, (ULONG)c, buf, n, &got);
    if (ret) *ret = got;
    if (s == (NTSTATUS)0xC0000023L) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }   /* BUFFER_TOO_SMALL */
    return nt_ok(s);
}

WINADVAPI BOOL WINAPI SetTokenInformation(HANDLE t, TOKEN_INFORMATION_CLASS c, LPVOID buf, DWORD n) { (void)t; (void)c; (void)buf; (void)n; return TRUE; }

/* The thread acts as @token (an impersonation token: a primary one is
 * copied into one first), or as itself again (0) */
static BOOL impersonate(HANDLE thread, HANDLE token)
{
    HANDLE imp = token;
    DWORD type = TokenImpersonation, n;
    if (token && GetTokenInformation(token, TokenType, &type, sizeof(type), &n) && type == TokenPrimary &&
        !DuplicateTokenEx(token, TOKEN_IMPERSONATE | TOKEN_QUERY, 0, SecurityImpersonation, TokenImpersonation, &imp))
        return FALSE;
    BOOL ok = nt_ok(NtSetInformationThread(thread, 5 /* ThreadImpersonationToken */, &imp, sizeof(imp)));
    if (imp != token) CloseHandle(imp);
    return ok;
}

WINADVAPI BOOL WINAPI ImpersonateSelf(SECURITY_IMPERSONATION_LEVEL level)
{
    HANDLE p, t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE, &p)) return FALSE;
    BOOL ok = DuplicateTokenEx(p, TOKEN_IMPERSONATE | TOKEN_QUERY, 0, level, TokenImpersonation, &t);
    CloseHandle(p);
    if (!ok) return FALSE;
    ok = impersonate(GetCurrentThread(), t);
    CloseHandle(t);
    return ok;
}
WINADVAPI BOOL WINAPI RevertToSelf(void) { return impersonate(GetCurrentThread(), 0); }
WINADVAPI BOOL WINAPI ImpersonateLoggedOnUser(HANDLE t) { return impersonate(GetCurrentThread(), t); }
WINADVAPI BOOL WINAPI ImpersonateAnonymousToken(HANDLE t) { return nt_ok(NtImpersonateAnonymousToken(t)); }
WINADVAPI BOOL WINAPI SetThreadToken(PHANDLE t, HANDLE token) { return impersonate(t ? *t : GetCurrentThread(), token); }

/* Whether @token (an impersonation token; NULL: the thread's, else the
 * process's) has @sid enabled: what an ACE naming @sid would grant it */
WINADVAPI BOOL WINAPI CheckTokenMembership(HANDLE token, PSID sid, PBOOL is_member)
{
    HANDLE t = token, p;
    if (!sid || !is_member || !IsValidSid(sid)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    *is_member = FALSE;
    if (!t && !OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &t)) {
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE, &p)) return FALSE;
        BOOL ok = DuplicateToken(p, SecurityIdentification, &t);
        CloseHandle(p);
        if (!ok) return FALSE;
    }
    BYTE acl_buf[sizeof(ACL) + 8 + SECURITY_MAX_SID_SIZE];
    PACL acl = (PACL)acl_buf;
    SECURITY_DESCRIPTOR sd;
    InitializeAcl(acl, sizeof(acl_buf), ACL_REVISION);
    AddAccessAllowedAce(acl, ACL_REVISION, 1, sid);
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE);
    SetSecurityDescriptorOwner(&sd, (PSID)g_system_sid, FALSE);
    SetSecurityDescriptorGroup(&sd, (PSID)g_system_sid, FALSE);
    GENERIC_MAPPING map = { 1, 1, 1, 1 };
    struct { PRIVILEGE_SET s; LUID_AND_ATTRIBUTES more[3]; } ps;
    DWORD psn = sizeof(ps), granted = 0;
    BOOL status = FALSE;
    BOOL ok = AccessCheck(&sd, t, 1, &map, &ps.s, &psn, &granted, &status);
    if (t != token) CloseHandle(t);
    if (!ok) return FALSE;
    *is_member = status && granted == 1;
    return TRUE;
}

/* A copy of @t with SIDs made deny-only, privileges removed and SIDs to
 * restrict it (an access needs both its groups and the restricting SIDs) */
WINADVAPI BOOL WINAPI CreateRestrictedToken(HANDLE t, DWORD flags, DWORD ndisable, PSID_AND_ATTRIBUTES disable, DWORD ndelete,
                                            PLUID_AND_ATTRIBUTES del, DWORD nrestrict, PSID_AND_ATTRIBUTES restricted, PHANDLE out)
{
    if (!out || ndisable > 64 || ndelete > 64 || nrestrict > 64) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD head = __builtin_offsetof(TOKEN_GROUPS, Groups);
    HANDLE heap = GetProcessHeap();
    TOKEN_GROUPS *d = 0, *r = 0;
    TOKEN_PRIVILEGES *p = 0;
    if (ndisable) d = HeapAlloc(heap, 0, head + ndisable * sizeof(SID_AND_ATTRIBUTES));
    if (nrestrict) r = HeapAlloc(heap, 0, head + nrestrict * sizeof(SID_AND_ATTRIBUTES));
    if (ndelete) p = HeapAlloc(heap, 0, __builtin_offsetof(TOKEN_PRIVILEGES, Privileges) + ndelete * sizeof(LUID_AND_ATTRIBUTES));
    BOOL ok = (!ndisable || d) && (!nrestrict || r) && (!ndelete || p);
    if (!ok) SetLastError(ERROR_NOT_ENOUGH_MEMORY);
    else {
        if (d) { d->GroupCount = ndisable; memcpy(d->Groups, disable, ndisable * sizeof(SID_AND_ATTRIBUTES)); }
        if (r) { r->GroupCount = nrestrict; memcpy(r->Groups, restricted, nrestrict * sizeof(SID_AND_ATTRIBUTES)); }
        if (p) { p->PrivilegeCount = ndelete; memcpy(p->Privileges, del, ndelete * sizeof(LUID_AND_ATTRIBUTES)); }
        ok = nt_ok(NtFilterToken(t, flags, d, p, r, out));
    }
    HeapFree(heap, 0, d);
    HeapFree(heap, 0, r);
    HeapFree(heap, 0, p);
    return ok;
}

WINADVAPI BOOL WINAPI IsTokenRestricted(HANDLE t)
{
    DWORD v = 0, n;
    if (!GetTokenInformation(t, TokenHasRestrictions, &v, sizeof(v), &n)) return FALSE;
    SetLastError(ERROR_SUCCESS);
    return v != 0;
}

static const char *const g_privs[] = {
    0, 0, "SeCreateTokenPrivilege", "SeAssignPrimaryTokenPrivilege", "SeLockMemoryPrivilege", "SeIncreaseQuotaPrivilege",
    "SeMachineAccountPrivilege", "SeTcbPrivilege", "SeSecurityPrivilege", "SeTakeOwnershipPrivilege", "SeLoadDriverPrivilege",
    "SeSystemProfilePrivilege", "SeSystemtimePrivilege", "SeProfileSingleProcessPrivilege", "SeIncreaseBasePriorityPrivilege",
    "SeCreatePagefilePrivilege", "SeCreatePermanentPrivilege", "SeBackupPrivilege", "SeRestorePrivilege", "SeShutdownPrivilege",
    "SeDebugPrivilege", "SeAuditPrivilege", "SeSystemEnvironmentPrivilege", "SeChangeNotifyPrivilege", "SeRemoteShutdownPrivilege",
    "SeUndockPrivilege", "SeSyncAgentPrivilege", "SeEnableDelegationPrivilege", "SeManageVolumePrivilege",
    "SeImpersonatePrivilege", "SeCreateGlobalPrivilege", "SeTrustedCredManAccessPrivilege", "SeRelabelPrivilege",
    "SeIncreaseWorkingSetPrivilege", "SeTimeZonePrivilege", "SeCreateSymbolicLinkPrivilege",
};

static int ieq_(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if ((*a | 0x20) != (*b | 0x20)) return 0;
    return *a == *b;
}

WINADVAPI BOOL WINAPI LookupPrivilegeValueA(LPCSTR sys, LPCSTR name, PLUID luid)
{
    (void)sys;
    for (unsigned i = 2; i < sizeof(g_privs) / sizeof(g_privs[0]); i++)
        if (ieq_(g_privs[i], name)) { luid->LowPart = i; luid->HighPart = 0; return TRUE; }
    SetLastError(1313 /* ERROR_NO_SUCH_PRIVILEGE */);
    return FALSE;
}

WINADVAPI BOOL WINAPI LookupPrivilegeValueW(LPCWSTR sys, LPCWSTR name, PLUID luid)
{
    (void)sys;
    char a[64];
    int i = 0;
    for (; name[i] && i < 63; i++) a[i] = (char)name[i];
    a[i] = 0;
    return LookupPrivilegeValueA(0, a, luid);
}

WINADVAPI BOOL WINAPI LookupPrivilegeNameW(LPCWSTR sys, PLUID luid, LPWSTR name, LPDWORD n)
{
    (void)sys;
    if (luid->HighPart || luid->LowPart < 2 || luid->LowPart >= sizeof(g_privs) / sizeof(g_privs[0])) {
        SetLastError(1313); return FALSE;
    }
    const char *s = g_privs[luid->LowPart];
    DWORD l = (DWORD)strlen_(s);
    if (!name || *n <= l) { *n = l + 1; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    for (DWORD i = 0; i <= l; i++) name[i] = (WCHAR)s[i];
    *n = l;
    return TRUE;
}

WINADVAPI BOOL WINAPI AdjustTokenPrivileges(HANDLE token, BOOL disable_all, PTOKEN_PRIVILEGES p, DWORD n, PTOKEN_PRIVILEGES prev, PDWORD ret)
{
    (void)token; (void)disable_all;
    if (prev && n >= 4) { prev->PrivilegeCount = 0; if (ret) *ret = 4; }
    (void)p;
    SetLastError(ERROR_SUCCESS);            /* everything is allowed anyway */
    return TRUE;
}

WINADVAPI BOOL WINAPI PrivilegeCheck(HANDLE token, PPRIVILEGE_SET ps, LPBOOL result) { (void)token; (void)ps; *result = TRUE; return TRUE; }

/* LogonUser: a local account (domain "", ".", NOVAOS or the computer's
 * name) and its password; the token is a new primary token for it, the
 * limited one for an administrator, as Windows gives with UAC on.  Every
 * logon type is interactive here (network logons need no blank-password
 * rule: nothing signs in over the network) */
static BOOL logon_utf8(const char *user, const char *domain, const char *pass, PHANDLE token)
{
    char pc[64];
    DWORD pcn = sizeof(pc);
    if (!GetComputerNameA(pc, &pcn)) pc[0] = 0;
    size_t dl = domain ? strlen_(domain) : 0;
    if (dl && !ieq_s(domain, dl, ".") && !ieq_s(domain, dl, "KANDAKA") && !ieq_s(domain, dl, pc)) {
        *token = 0;
        SetLastError(1355 /* ERROR_NO_SUCH_DOMAIN */);
        return FALSE;
    }
    const char *at = user;                              /* user@domain */
    char name[21];
    size_t i = 0;
    for (; at && at[i] && at[i] != '@' && i < 20; i++) name[i] = at[i];
    name[i] = 0;
    NOVA_ACCOUNT_REQUEST rq;
    memset(&rq, 0, sizeof(rq));
    memcpy(rq.Name, name, i + 1);
    for (int j = 0; pass && pass[j] && j < 256; j++) rq.Password[j] = pass[j];
    HANDLE h = 0;
    ULONG got = 0;
    NTSTATUS st = NtNovaAccount(NOVA_ACCOUNT_LOGON, &rq, sizeof(rq), &h, sizeof(h), &got);
    memset(&rq, 0, sizeof(rq));
    *token = st ? 0 : h;
    if (st) { SetLastError(st == (NTSTATUS)0xC0000072 ? 1331 /* ERROR_ACCOUNT_DISABLED */ : 1326 /* ERROR_LOGON_FAILURE */); return FALSE; }
    SetLastError(ERROR_SUCCESS);
    return TRUE;
}

static char *w2u(LPCWSTR w)
{
    if (!w) return 0;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, 0, 0, 0, 0);
    char *s = n > 0 ? HeapAlloc(GetProcessHeap(), 0, (SIZE_T)n) : 0;
    if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, 0, 0);
    return s;
}

static void free_secret(char *s)
{
    if (!s) return;
    for (char *p = s; *p; p++) *(volatile char *)p = 0;
    HeapFree(GetProcessHeap(), 0, s);
}

WINADVAPI BOOL WINAPI LogonUserW(LPCWSTR user, LPCWSTR domain, LPCWSTR pass, DWORD type, DWORD prov, PHANDLE token)
{
    (void)type; (void)prov;
    char *u = w2u(user), *d = w2u(domain), *p = w2u(pass);
    BOOL ok = u ? logon_utf8(u, d, p, token) : (SetLastError(ERROR_INVALID_PARAMETER), FALSE);
    DWORD e = GetLastError();
    free_secret(u); free_secret(d); free_secret(p);
    SetLastError(e);
    return ok;
}

WINADVAPI BOOL WINAPI LogonUserA(LPCSTR user, LPCSTR domain, LPCSTR pass, DWORD type, DWORD prov, PHANDLE token)
{
    (void)type; (void)prov;
    if (!user) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    return logon_utf8(user, domain, pass, token);
}

WINADVAPI BOOL WINAPI LogonUserExW(LPCWSTR user, LPCWSTR domain, LPCWSTR pass, DWORD type, DWORD prov, PHANDLE token,
                                   PSID *logon_sid, PVOID *profile, LPDWORD profile_len, PVOID quota)
{
    if (logon_sid) *logon_sid = 0;
    if (profile) *profile = 0;
    if (profile_len) *profile_len = 0;
    (void)quota;
    return LogonUserW(user, domain, pass, type, prov, token);
}

/* Starts the program suspended, gives it @token (NtSetInformationProcess
 * ProcessAccessToken, as Windows' CreateProcessAsUser does) and lets it
 * run unless the caller asked for it suspended.  No token: the caller's. */
static BOOL create_with_token(HANDLE token, LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
                              BOOL inherit, DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si,
                              LPPROCESS_INFORMATION pi)
{
    if (!token) return CreateProcessW(app, cmd, pa, ta, inherit, flags, env, dir, si, pi);
    if (!CreateProcessW(app, cmd, pa, ta, inherit, flags | CREATE_SUSPENDED, env, dir, si, pi)) return FALSE;
    struct { HANDLE token, thread; } at = { token, pi->hThread };
    NTSTATUS st = NtSetInformationProcess(pi->hProcess, 9 /* ProcessAccessToken */, &at, sizeof(at));
    if (!NT_SUCCESS(st)) {
        TerminateProcess(pi->hProcess, 1);
        CloseHandle(pi->hThread);
        CloseHandle(pi->hProcess);
        SetLastError(RtlNtStatusToDosError(st));
        return FALSE;
    }
    if (!(flags & CREATE_SUSPENDED)) ResumeThread(pi->hThread);
    return TRUE;
}

WINADVAPI BOOL WINAPI CreateProcessAsUserW(HANDLE token, LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
                                           BOOL inherit, DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si,
                                           LPPROCESS_INFORMATION pi)
{
    return create_with_token(token, app, cmd, pa, ta, inherit, flags, env, dir, si, pi);
}

WINADVAPI BOOL WINAPI CreateProcessWithTokenW(HANDLE token, DWORD logon, LPCWSTR app, LPWSTR cmd, DWORD flags, LPVOID env,
                                              LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi)
{
    (void)logon;
    return create_with_token(token, app, cmd, 0, 0, FALSE, flags, env, dir, si, pi);
}

/* -----------------------------------------------------------------------
 * User name
 * ----------------------------------------------------------------------- */
/* The calling thread's account (its token's, as Windows' GetUserName);
 * %USERNAME% when the token is no local account's */
const char *user_name(void)
{
    static char name[64];
    NOVA_ACCOUNT a;
    ULONG rid = token_rid(0);
    if (rid && account_call(NOVA_ACCOUNT_GET, rid, 0, 0, &a)) { memcpy(name, a.Name, sizeof(a.Name)); return name; }
    DWORD n = GetEnvironmentVariableA("USERNAME", name, sizeof(name));
    if (!n || n >= sizeof(name)) memcpy(name, "User", 5);
    return name;
}

WINADVAPI BOOL WINAPI GetUserNameA(LPSTR buf, LPDWORD n)
{
    const char *u = user_name();
    DWORD l = (DWORD)strlen_(u);
    if (!buf || *n <= l) { *n = l + 1; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(buf, u, l + 1);
    *n = l + 1;
    return TRUE;
}

WINADVAPI BOOL WINAPI GetUserNameW(LPWSTR buf, LPDWORD n)
{
    const char *u = user_name();
    int l = MultiByteToWideChar(CP_UTF8, 0, u, -1, 0, 0);
    if (!buf || *n < (DWORD)l) { *n = (DWORD)l; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    MultiByteToWideChar(CP_UTF8, 0, u, -1, buf, l);
    *n = (DWORD)l;
    return TRUE;
}

/* -----------------------------------------------------------------------
 * Security descriptors, ACLs, access checks
 * ----------------------------------------------------------------------- */
WINADVAPI BOOL WINAPI InitializeSecurityDescriptor(PSECURITY_DESCRIPTOR sd, DWORD rev)
{
    if (rev != SECURITY_DESCRIPTOR_REVISION) { SetLastError(1305 /* ERROR_UNKNOWN_REVISION */); return FALSE; }
    memset(sd, 0, sizeof(SECURITY_DESCRIPTOR));
    ((SECURITY_DESCRIPTOR *)sd)->Revision = 1;
    return TRUE;
}

WINADVAPI BOOL WINAPI IsValidSecurityDescriptor(PSECURITY_DESCRIPTOR sd) { return sd && ((SECURITY_DESCRIPTOR *)sd)->Revision == 1; }

/* Only the inheritance bits (and SE_RM_CONTROL_VALID) may be changed */
WINADVAPI BOOL WINAPI SetSecurityDescriptorControl(PSECURITY_DESCRIPTOR sd, SECURITY_DESCRIPTOR_CONTROL mask,
                                                   SECURITY_DESCRIPTOR_CONTROL set)
{
    if (!sd || (mask & ~0x7F00) || (set & ~mask)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    SECURITY_DESCRIPTOR *s = sd;
    s->Control = (SECURITY_DESCRIPTOR_CONTROL)((s->Control & ~mask) | set);
    return TRUE;
}

/* self-relative descriptors keep offsets where absolute ones keep pointers */
static void *sd_part(PSECURITY_DESCRIPTOR sd, int which)
{
    SECURITY_DESCRIPTOR *s = sd;
    if (s->Control & SE_SELF_RELATIVE) {
        DWORD off = ((DWORD *)((BYTE *)sd + 4))[which];
        return off ? (BYTE *)sd + off : 0;
    }
    return which == 0 ? s->Owner : which == 1 ? s->Group : which == 2 ? (void *)s->Sacl : (void *)s->Dacl;
}

WINADVAPI BOOL WINAPI SetSecurityDescriptorDacl(PSECURITY_DESCRIPTOR sd, BOOL present, PACL acl, BOOL defaulted)
{
    SECURITY_DESCRIPTOR *s = sd;
    if (s->Control & SE_SELF_RELATIVE) { SetLastError(1336 /* ERROR_INVALID_SECURITY_DESCR */); return FALSE; }
    s->Control = (WORD)((s->Control & ~0x000C) | (present ? SE_DACL_PRESENT : 0) | (defaulted ? 0x0008 : 0));
    s->Dacl = present ? acl : 0;
    return TRUE;
}

WINADVAPI BOOL WINAPI GetSecurityDescriptorDacl(PSECURITY_DESCRIPTOR sd, LPBOOL present, PACL *acl, LPBOOL defaulted)
{
    SECURITY_DESCRIPTOR *s = sd;
    *present = (s->Control & SE_DACL_PRESENT) != 0;
    *acl = *present ? sd_part(sd, 3) : 0;
    if (defaulted) *defaulted = (s->Control & 0x0008) != 0;
    return TRUE;
}

WINADVAPI BOOL WINAPI SetSecurityDescriptorOwner(PSECURITY_DESCRIPTOR sd, PSID o, BOOL def)
{
    SECURITY_DESCRIPTOR *s = sd;
    s->Owner = o;
    s->Control = (WORD)((s->Control & ~1) | (def ? 1 : 0));
    return TRUE;
}

WINADVAPI BOOL WINAPI SetSecurityDescriptorGroup(PSECURITY_DESCRIPTOR sd, PSID g, BOOL def)
{
    SECURITY_DESCRIPTOR *s = sd;
    s->Group = g;
    s->Control = (WORD)((s->Control & ~2) | (def ? 2 : 0));
    return TRUE;
}

WINADVAPI BOOL WINAPI GetSecurityDescriptorOwner(PSECURITY_DESCRIPTOR sd, PSID *o, LPBOOL def)
{
    *o = sd_part(sd, 0);
    if (def) *def = (((SECURITY_DESCRIPTOR *)sd)->Control & 1) != 0;
    return TRUE;
}

WINADVAPI BOOL WINAPI GetSecurityDescriptorGroup(PSECURITY_DESCRIPTOR sd, PSID *g, LPBOOL def)
{
    *g = sd_part(sd, 1);
    if (def) *def = (((SECURITY_DESCRIPTOR *)sd)->Control & 2) != 0;
    return TRUE;
}

WINADVAPI BOOL WINAPI SetSecurityDescriptorSacl(PSECURITY_DESCRIPTOR sd, BOOL present, PACL acl, BOOL def)
{
    (void)def;
    SECURITY_DESCRIPTOR *s = sd;
    s->Sacl = present ? acl : 0;
    return TRUE;
}

WINADVAPI BOOL WINAPI GetSecurityDescriptorControl(PSECURITY_DESCRIPTOR sd, PSECURITY_DESCRIPTOR_CONTROL c, LPDWORD rev)
{
    *c = ((SECURITY_DESCRIPTOR *)sd)->Control;
    *rev = ((SECURITY_DESCRIPTOR *)sd)->Revision;
    return TRUE;
}

static DWORD acl_len(PACL a) { return a ? a->AclSize : 0; }

WINADVAPI DWORD WINAPI GetSecurityDescriptorLength(PSECURITY_DESCRIPTOR sd)
{
    DWORD n = 20;
    PSID o = sd_part(sd, 0), g = sd_part(sd, 1);
    n += (o ? GetLengthSid(o) : 0) + (g ? GetLengthSid(g) : 0) + acl_len(sd_part(sd, 2)) + acl_len(sd_part(sd, 3));
    return n;
}

/* A self-relative copy of @sd */
static BOOL make_self_relative(PSECURITY_DESCRIPTOR sd, BYTE *out, DWORD *n)
{
    DWORD need = GetSecurityDescriptorLength(sd);
    if (!out || *n < need) { *n = need; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memset(out, 0, 20);
    out[0] = 1;
    WORD control = (WORD)(((SECURITY_DESCRIPTOR *)sd)->Control | SE_SELF_RELATIVE);
    memcpy(out + 2, &control, 2);
    DWORD off = 20;
    for (int i = 0; i < 4; i++) {
        void *p = sd_part(sd, i);
        if (!p) continue;
        DWORD l = i < 2 ? GetLengthSid(p) : acl_len(p);
        memcpy(out + off, p, l);
        memcpy(out + 4 + 4 * i, &off, 4);
        off += l;
    }
    *n = need;
    return TRUE;
}

WINADVAPI BOOL WINAPI MakeSelfRelativeSD(PSECURITY_DESCRIPTOR abs, PSECURITY_DESCRIPTOR rel, LPDWORD n)
{
    return make_self_relative(abs, rel, n);
}

/* An absolute copy of the self-relative @rel: the header in @abs and each
 * part in its own buffer; every size is checked (and the needed ones
 * returned) before anything is written */
WINADVAPI BOOL WINAPI MakeAbsoluteSD(PSECURITY_DESCRIPTOR rel, PSECURITY_DESCRIPTOR abs, LPDWORD abs_n,
                                     PACL dacl, LPDWORD dacl_n, PACL sacl, LPDWORD sacl_n,
                                     PSID owner, LPDWORD owner_n, PSID group, LPDWORD group_n)
{
    SECURITY_DESCRIPTOR *r = rel;
    if (!r || !abs_n || !dacl_n || !sacl_n || !owner_n || !group_n) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (!(r->Control & SE_SELF_RELATIVE)) { SetLastError(1305 /* ERROR_BAD_DESCRIPTOR_FORMAT */); return FALSE; }
    PSID o = sd_part(rel, 0), g = sd_part(rel, 1);
    PACL sa = sd_part(rel, 2), da = sd_part(rel, 3);
    DWORD need[5] = { sizeof(SECURITY_DESCRIPTOR), acl_len(da), acl_len(sa), o ? GetLengthSid(o) : 0, g ? GetLengthSid(g) : 0 };
    LPDWORD have[5] = { abs_n, dacl_n, sacl_n, owner_n, group_n };
    BOOL small = FALSE;
    for (int i = 0; i < 5; i++) if (*have[i] < need[i]) small = TRUE;
    if (small || !abs || (need[1] && !dacl) || (need[2] && !sacl) || (need[3] && !owner) || (need[4] && !group)) {
        for (int i = 0; i < 5; i++) *have[i] = need[i];
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return FALSE;
    }
    SECURITY_DESCRIPTOR *a = abs;
    memset(a, 0, sizeof(*a));
    a->Revision = r->Revision;
    a->Control = (WORD)(r->Control & ~SE_SELF_RELATIVE);
    if (da) { memcpy(dacl, da, need[1]); a->Dacl = dacl; }
    if (sa) { memcpy(sacl, sa, need[2]); a->Sacl = sacl; }
    if (o) { memcpy(owner, o, need[3]); a->Owner = owner; }
    if (g) { memcpy(group, g, need[4]); a->Group = group; }
    for (int i = 0; i < 5; i++) *have[i] = need[i];
    return TRUE;
}

WINADVAPI BOOL WINAPI InitializeAcl(PACL acl, DWORD n, DWORD rev)
{
    if (n < sizeof(ACL)) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memset(acl, 0, sizeof(ACL));
    acl->AclRevision = (BYTE)rev;
    acl->AclSize = (WORD)n;
    return TRUE;
}

WINADVAPI BOOL WINAPI IsValidAcl(PACL acl) { return acl && acl->AclRevision >= 2 && acl->AclRevision <= 4; }

static DWORD acl_used(PACL acl)
{
    DWORD o = sizeof(ACL);
    for (WORD i = 0; i < acl->AceCount; i++) o += ((ACE_HEADER *)((BYTE *)acl + o))->AceSize;
    return o;
}

static BOOL add_ace(PACL acl, BYTE type, DWORD flags, DWORD mask, PSID sid)
{
    DWORD sl = GetLengthSid(sid), size = 8 + sl, at = acl_used(acl);
    if (at + size > acl->AclSize) { SetLastError(1344 /* ERROR_ALLOTTED_SPACE_EXCEEDED */); return FALSE; }
    ACCESS_ALLOWED_ACE *a = (ACCESS_ALLOWED_ACE *)((BYTE *)acl + at);
    a->Header.AceType = type;
    a->Header.AceFlags = (BYTE)flags;
    a->Header.AceSize = (WORD)size;
    a->Mask = mask;
    memcpy(&a->SidStart, sid, sl);
    acl->AceCount++;
    return TRUE;
}

WINADVAPI BOOL WINAPI AddAccessAllowedAce(PACL acl, DWORD rev, DWORD mask, PSID sid) { (void)rev; return add_ace(acl, 0, 0, mask, sid); }
WINADVAPI BOOL WINAPI AddAccessAllowedAceEx(PACL acl, DWORD rev, DWORD f, DWORD mask, PSID sid) { (void)rev; return add_ace(acl, 0, f, mask, sid); }
WINADVAPI BOOL WINAPI AddAccessDeniedAce(PACL acl, DWORD rev, DWORD mask, PSID sid) { (void)rev; return add_ace(acl, 1, 0, mask, sid); }
WINADVAPI BOOL WINAPI AddAccessDeniedAceEx(PACL acl, DWORD rev, DWORD f, DWORD mask, PSID sid) { (void)rev; return add_ace(acl, 1, f, mask, sid); }
WINADVAPI BOOL WINAPI AddMandatoryAce(PACL acl, DWORD rev, DWORD f, DWORD policy, PSID sid) { (void)rev; return add_ace(acl, 0x11, f, policy, sid); }

WINADVAPI BOOL WINAPI GetAce(PACL acl, DWORD i, LPVOID *ace)
{
    if (i >= acl->AceCount) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD o = sizeof(ACL);
    for (DWORD k = 0; k < i; k++) o += ((ACE_HEADER *)((BYTE *)acl + o))->AceSize;
    *ace = (BYTE *)acl + o;
    return TRUE;
}

WINADVAPI BOOL WINAPI GetAclInformation(PACL acl, LPVOID info, DWORD n, int cls)
{
    if (cls == 1) {                                         /* AclRevisionInformation */
        if (n < 4) return FALSE;
        *(DWORD *)info = acl->AclRevision;
    } else {                                                /* AclSizeInformation */
        if (n < 12) return FALSE;
        DWORD used = acl_used(acl);
        ((DWORD *)info)[0] = acl->AceCount;
        ((DWORD *)info)[1] = used;
        ((DWORD *)info)[2] = acl->AclSize - used;
    }
    return TRUE;
}

WINADVAPI VOID WINAPI MapGenericMask(PDWORD mask, PGENERIC_MAPPING m)
{
    if (*mask & GENERIC_READ) *mask |= m->GenericRead;
    if (*mask & GENERIC_WRITE) *mask |= m->GenericWrite;
    if (*mask & GENERIC_EXECUTE) *mask |= m->GenericExecute;
    if (*mask & GENERIC_ALL) *mask |= m->GenericAll;
    *mask &= ~(DWORD)(GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE | GENERIC_ALL);
}

WINADVAPI BOOL WINAPI AccessCheck(PSECURITY_DESCRIPTOR sd, HANDLE token, DWORD want, PGENERIC_MAPPING m, PPRIVILEGE_SET ps,
                                  LPDWORD psn, LPDWORD granted, LPBOOL status)
{
    NTSTATUS result;
    NTSTATUS s = NtAccessCheck(sd, token, want, m, ps, psn, granted, &result);   /* evaluates the DACL */
    if (!NT_SUCCESS(s)) { SetLastError(RtlNtStatusToDosError(s)); return FALSE; }
    *status = NT_SUCCESS(result);
    if (!*status) SetLastError(ERROR_ACCESS_DENIED);
    return TRUE;
}

/* The descriptor every object has: owned by the user, no DACL (full access) */
static PSECURITY_DESCRIPTOR default_sd(void)
{
    SECURITY_DESCRIPTOR abs;
    InitializeSecurityDescriptor(&abs, 1);
    abs.Owner = (PSID)g_user_sid;
    abs.Group = (PSID)g_users_sid;
    DWORD n = 0;
    make_self_relative(&abs, 0, &n);
    BYTE *sd = LocalAlloc(LMEM_ZEROINIT, n);
    if (sd) make_self_relative(&abs, sd, &n);
    return sd;
}

/* A file or directory, opened to read or change its descriptor: with
 * only the right that needs (READ_CONTROL, WRITE_DAC, WRITE_OWNER), as
 * Windows does, so an owner whose DACL grants nothing still gets in */
static HANDLE open_named(LPCWSTR name, SECURITY_INFORMATION si, BOOL write)
{
    DWORD access = !write ? 0x00020000 /* READ_CONTROL */
                 : ((si & DACL_SECURITY_INFORMATION) ? 0x00040000 /* WRITE_DAC */ : 0) |
                   ((si & (OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION)) ? 0x00080000 /* WRITE_OWNER */ : 0);
    UNICODE_STRING nt;
    if (!name || !RtlDosPathNameToNtPathName_U(name, &nt, 0, 0)) { SetLastError(ERROR_PATH_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    OBJECT_ATTRIBUTES oa;
    memset(&oa, 0, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.ObjectName = &nt;
    oa.Attributes = OBJ_CASE_INSENSITIVE;
    IO_STATUS_BLOCK io;
    HANDLE h = 0;
    NTSTATUS s = NtOpenFile(&h, access, &oa, &io, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            0x00004000 /* FILE_OPEN_FOR_BACKUP_INTENT: directories too */);
    RtlFreeUnicodeString(&nt);
    if (!NT_SUCCESS(s)) { SetLastError(RtlNtStatusToDosError(s)); return INVALID_HANDLE_VALUE; }
    return h;
}

/* The descriptor of the object @h (LocalAlloc'd) */
static DWORD query_sd(HANDLE h, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR *out)
{
    ULONG need = 0;
    NTSTATUS s = NtQuerySecurityObject(h, si & 7, 0, 0, &need);
    if (s != (NTSTATUS)0xC0000023 /* STATUS_BUFFER_TOO_SMALL */ && !NT_SUCCESS(s)) return RtlNtStatusToDosError(s);
    BYTE *sd = LocalAlloc(LMEM_ZEROINIT, need ? need : 20);
    if (!sd) return ERROR_NOT_ENOUGH_MEMORY;
    s = NtQuerySecurityObject(h, si & 7, sd, need, &need);
    if (!NT_SUCCESS(s)) { LocalFree(sd); return RtlNtStatusToDosError(s); }
    *out = sd;
    return ERROR_SUCCESS;
}

static DWORD security_info(HANDLE h, SECURITY_INFORMATION si, PSID *owner, PSID *group, PACL *dacl, PACL *sacl,
                           PSECURITY_DESCRIPTOR *sd)
{
    PSECURITY_DESCRIPTOR d;
    DWORD e = query_sd(h, si, &d);
    if (e) return e;
    if (owner) *owner = sd_part(d, 0);
    if (group) *group = sd_part(d, 1);
    if (dacl) *dacl = sd_part(d, 3);
    if (sacl) *sacl = 0;
    if (sd) *sd = d;
    else LocalFree(d);                      /* only the pointers were wanted: MSDN requires @sd with them */
    return ERROR_SUCCESS;
}

/* The descriptor of what keeps none (owned by the user, no DACL) */
static DWORD default_info(PSID *owner, PSID *group, PACL *dacl, PACL *sacl, PSECURITY_DESCRIPTOR *sd)
{
    PSECURITY_DESCRIPTOR d = default_sd();
    if (!d) return ERROR_NOT_ENOUGH_MEMORY;
    if (owner) *owner = sd_part(d, 0);
    if (group) *group = sd_part(d, 1);
    if (dacl) *dacl = 0;
    if (sacl) *sacl = 0;
    if (sd) *sd = d;
    else LocalFree(d);                      /* only the pointers were wanted: MSDN requires @sd with them */
    return ERROR_SUCCESS;
}

static DWORD named_info(LPCWSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION si, PSID *owner, PSID *group,
                        PACL *dacl, PACL *sacl, PSECURITY_DESCRIPTOR *sd)
{
    if (t != SE_FILE_OBJECT) return default_info(owner, group, dacl, sacl, sd);
    HANDLE h = open_named(name, si, FALSE);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD e = security_info(h, si, owner, group, dacl, sacl, sd);
    CloseHandle(h);
    return e;
}

WINADVAPI DWORD WINAPI GetNamedSecurityInfoW(LPCWSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION si, PSID *owner, PSID *group,
                                             PACL *dacl, PACL *sacl, PSECURITY_DESCRIPTOR *sd)
{
    return named_info(name, t, si, owner, group, dacl, sacl, sd);
}

WINADVAPI DWORD WINAPI GetNamedSecurityInfoA(LPCSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION si, PSID *owner, PSID *group,
                                             PACL *dacl, PACL *sacl, PSECURITY_DESCRIPTOR *sd)
{
    WCHAR w[MAX_PATH];
    if (!MultiByteToWideChar(CP_ACP, 0, name, -1, w, MAX_PATH)) return ERROR_INVALID_NAME;
    return named_info(w, t, si, owner, group, dacl, sacl, sd);
}

WINADVAPI DWORD WINAPI GetSecurityInfo(HANDLE h, SE_OBJECT_TYPE t, SECURITY_INFORMATION si, PSID *owner, PSID *group,
                                       PACL *dacl, PACL *sacl, PSECURITY_DESCRIPTOR *sd)
{
    /* NovaOS's one window station and desktop are user32 pseudo handles,
     * not kernel objects: they carry the default descriptor */
    if (t == SE_WINDOW_OBJECT) return default_info(owner, group, dacl, sacl, sd);
    return security_info(h, si, owner, group, dacl, sacl, sd);
}

WINADVAPI BOOL WINAPI GetKernelObjectSecurity(HANDLE h, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd, DWORD n, LPDWORD need)
{
    ULONG got = 0;
    NTSTATUS st = NtQuerySecurityObject(h, si, sd, n, &got);
    if (need) *need = got;
    if (st == (NTSTATUS)0xC0000023L) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    if (!NT_SUCCESS(st)) { SetLastError(RtlNtStatusToDosError(st)); return FALSE; }
    return TRUE;
}

/* Give @h the parts @si names (a SACL is not kept); @control: the DACL's
 * SE_DACL_PROTECTED and SE_DACL_AUTO_INHERITED bits */
static DWORD set_parts(HANDLE h, SECURITY_INFORMATION si, PSID o, PSID g, PACL d, SECURITY_DESCRIPTOR_CONTROL control)
{
    SECURITY_DESCRIPTOR abs;
    InitializeSecurityDescriptor(&abs, SECURITY_DESCRIPTOR_REVISION);
    if (si & OWNER_SECURITY_INFORMATION) abs.Owner = o;
    if (si & GROUP_SECURITY_INFORMATION) abs.Group = g;
    if (si & DACL_SECURITY_INFORMATION) {
        SetSecurityDescriptorDacl(&abs, TRUE, d, FALSE);
        abs.Control |= control;
    }
    NTSTATUS s = NtSetSecurityObject(h, si & 7, &abs);
    return NT_SUCCESS(s) ? ERROR_SUCCESS : RtlNtStatusToDosError(s);
}

#define ACE_OI  0x01
#define ACE_CI  0x02
#define ACE_NP  0x04
#define ACE_IO  0x08
#define ACE_INH 0x10

/* The folder @name is in ("C:\a\b" -> "C:\a"; "C:\a" -> "C:\"); FALSE for a root */
static BOOL parent_of(LPCWSTR name, WCHAR *out, int cap)
{
    int n = 0;
    while (name[n] && n < cap - 1) { out[n] = name[n]; n++; }
    out[n] = 0;
    while (n > 3 && (out[n - 1] == '\\' || out[n - 1] == '/')) out[--n] = 0;
    while (n > 0 && out[n - 1] != '\\' && out[n - 1] != '/') n--;
    if (n <= 0 || (n == 3 && out[1] == ':' && !out[3])) return FALSE;
    if (n == 3 && out[1] == ':') { out[3] = 0; return TRUE; }            /* the drive's root keeps its "\" */
    out[n - 1] = 0;
    return n > 1;
}

/* Windows' automatic inheritance, as SetNamedSecurityInfo applies it to an
 * unprotected DACL: the explicit entries of @d (any marked inherited are
 * dropped), then the entries @name's folder passes to it: to a file what
 * it marks OBJECT_INHERIT, to a folder what it marks CONTAINER_INHERIT
 * (still inheritable unless NO_PROPAGATE) and, inherit-only, what it
 * marks OBJECT_INHERIT for the files inside.  CREATOR OWNER and CREATOR
 * GROUP stand for @name's owner and group.  LocalAlloc'd. */
static DWORD auto_inherit(LPCWSTR name, PACL d, PACL *out)
{
    *out = 0;
    WCHAR parent[MAX_PATH];
    PACL pd = 0;
    PSECURITY_DESCRIPTOR psd = 0, osd = 0;
    PSID owner = 0, group = 0;
    if (parent_of(name, parent, MAX_PATH))
        GetNamedSecurityInfoW(parent, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, 0, 0, &pd, 0, &psd);
    GetNamedSecurityInfoW(name, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION, &owner, &group, 0, 0, &osd);
    DWORD attr = GetFileAttributesW(name);
    BOOL dir = attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
    static const BYTE creator_owner[] = { 1, 1, 0, 0, 0, 0, 0, 3, 0, 0, 0, 0 }, creator_group[] = { 1, 1, 0, 0, 0, 0, 0, 3, 1, 0, 0, 0 };

    /* two passes: measure, then write */
    DWORD size = 8, count = 0;
    BYTE *acl = 0;
    for (int pass = 0; pass < 2; pass++) {
        DWORD at = 8;
        count = 0;
        for (int from = 0; from < 2; from++) {
            PACL src = from ? pd : d;
            if (!src) continue;
            const BYTE *p = (const BYTE *)src + 8, *end = (const BYTE *)src + src->AclSize;
            for (WORD i = 0; i < src->AceCount && p + 8 <= end; i++) {
                const ACE_HEADER *h = (const ACE_HEADER *)p;
                if (h->AceSize < 8 || p + h->AceSize > end) break;
                const BYTE *ace = p;
                p += h->AceSize;
                BYTE fl = h->AceFlags, nf = fl;
                const BYTE *sid = ace + 8;
                if (!from) {
                    if (fl & ACE_INH) continue;
                    if (pass) memcpy(acl + at, ace, h->AceSize);
                    at += h->AceSize;
                    count++;
                    continue;
                }
                if (h->AceType > 1 || h->AceSize < 16) continue;            /* (allow and deny entries) */
                if (!(fl & (ACE_OI | ACE_CI)) || (!dir && !(fl & ACE_OI))) continue;
                BOOL for_files = dir && !(fl & ACE_CI);
                if (for_files && (fl & ACE_NP)) continue;
                nf = (BYTE)(ACE_INH | (dir && !(fl & ACE_NP) ? fl & (ACE_OI | ACE_CI) : 0) | (for_files ? ACE_IO : 0));
                if (!for_files && owner && EqualSid((PSID)sid, (PSID)creator_owner)) sid = owner;
                else if (!for_files && group && EqualSid((PSID)sid, (PSID)creator_group)) sid = group;
                DWORD len = 8 + GetLengthSid((PSID)sid);
                if (pass) {
                    ACE_HEADER *o = (ACE_HEADER *)(acl + at);
                    o->AceType = h->AceType;
                    o->AceFlags = nf;
                    o->AceSize = (WORD)len;
                    memcpy(acl + at + 4, ace + 4, 4);
                    memcpy(acl + at + 8, sid, len - 8);
                }
                at += len;
                count++;
            }
        }
        if (!pass) {
            size = at;
            acl = size <= 0xFFFF ? LocalAlloc(LMEM_FIXED | LMEM_ZEROINIT, size) : 0;
            if (!acl) break;
        }
    }
    if (psd) LocalFree(psd);
    if (osd) LocalFree(osd);
    if (!acl) return size > 0xFFFF ? ERROR_INVALID_PARAMETER : ERROR_NOT_ENOUGH_MEMORY;
    PACL a = (PACL)acl;
    a->AclRevision = d && d->AclRevision > ACL_REVISION ? d->AclRevision : ACL_REVISION;
    a->AclSize = (WORD)size;
    a->AceCount = (WORD)count;
    *out = a;
    return ERROR_SUCCESS;
}

/* SetNamedSecurityInfo: for files and folders a DACL is protected (kept as
 * given) with PROTECTED_DACL_SECURITY_INFORMATION, inherits from the
 * folder with UNPROTECTED_DACL_SECURITY_INFORMATION, and with neither
 * stays as protected as it was.  (Folders and files inside are not
 * visited: those without a DACL of their own inherit as they are opened.) */
static DWORD set_named(LPCWSTR name, SECURITY_INFORMATION si, PSID o, PSID g, PACL d)
{
    if (!(si & 7)) return ERROR_SUCCESS;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    PACL merged = 0;
    if (si & DACL_SECURITY_INFORMATION) {
        BOOL prot;
        if (si & PROTECTED_DACL_SECURITY_INFORMATION) prot = TRUE;
        else if (si & UNPROTECTED_DACL_SECURITY_INFORMATION) prot = FALSE;
        else {
            PSECURITY_DESCRIPTOR cur = 0;
            SECURITY_DESCRIPTOR_CONTROL c = 0;
            DWORD rev;
            if (!GetNamedSecurityInfoW(name, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, 0, 0, 0, 0, &cur) && cur)
                GetSecurityDescriptorControl(cur, &c, &rev);
            if (cur) LocalFree(cur);
            prot = (c & SE_DACL_PROTECTED) != 0;
        }
        if (prot) control = SE_DACL_PROTECTED;
        else if (d) {                                       /* (a NULL DACL lets everyone in: nothing to inherit) */
            DWORD e = auto_inherit(name, d, &merged);
            if (e) return e;
            d = merged;
            control = SE_DACL_AUTO_INHERITED;
        }
    }
    HANDLE h = open_named(name, si, TRUE);
    DWORD e = h == INVALID_HANDLE_VALUE ? GetLastError() : set_parts(h, si, o, g, d, control);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (merged) LocalFree(merged);
    return e;
}

WINADVAPI DWORD WINAPI SetNamedSecurityInfoW(LPWSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION si, PSID o, PSID g, PACL d, PACL s)
{
    (void)s;
    if (t != SE_FILE_OBJECT) return ERROR_SUCCESS;          /* (nowhere to keep one) */
    return set_named(name, si, o, g, d);
}

WINADVAPI DWORD WINAPI SetNamedSecurityInfoA(LPSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION si, PSID o, PSID g, PACL d, PACL s)
{
    (void)s;
    if (t != SE_FILE_OBJECT) return ERROR_SUCCESS;
    WCHAR w[MAX_PATH];
    if (!name || !MultiByteToWideChar(CP_ACP, 0, name, -1, w, MAX_PATH)) return ERROR_INVALID_NAME;
    return set_named(w, si, o, g, d);
}

/* TreeResetNamedSecurityInfo: @name gets the owner, group and DACL as
 * SetNamedSecurityInfo sets them, and every file and folder below it the
 * same owner and group and a DACL that only inherits from its folder (its
 * own explicit entries kept with @keep), visited top-down so each inherits
 * what its folder now has.  @fn hears of each object as @invoke asks
 * (ProgressInvokeEveryObject 2, ProgressInvokeOnError 3) and may cancel
 * (ProgressCancelOperation 4). */
typedef void (WINAPI *tree_progress_t)(LPWSTR, DWORD, DWORD *, PVOID, BOOL);

static BOOL tree_reset(WCHAR *path, SIZE_T cap, SECURITY_INFORMATION si, PSID o, PSID g, BOOL keep,
                       tree_progress_t fn, DWORD *invoke, PVOID args)
{
    SIZE_T len = (SIZE_T)lstrlenW(path);
    if (len + 3 >= cap) return TRUE;
    memcpy(path + len, L"\\*", 3 * sizeof(WCHAR));
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(path, &fd);
    path[len] = 0;
    if (f == INVALID_HANDLE_VALUE) return TRUE;
    BOOL go = TRUE;
    do {
        if (!lstrcmpW(fd.cFileName, L".") || !lstrcmpW(fd.cFileName, L"..")) continue;
        SIZE_T n = (SIZE_T)lstrlenW(fd.cFileName);
        if (len + 1 + n >= cap) continue;
        path[len] = '\\';
        memcpy(path + len + 1, fd.cFileName, (n + 1) * sizeof(WCHAR));
        PACL d = 0;
        PSECURITY_DESCRIPTOR cur = 0;
        static const ACL empty = { ACL_REVISION, 0, sizeof(ACL), 0, 0 };
        SECURITY_INFORMATION csi = si & (OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION);
        if (si & DACL_SECURITY_INFORMATION) {
            csi |= DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION;
            if (keep) GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, 0, 0, &d, 0, &cur);
            if (!d) d = (PACL)&empty;                       /* (auto_inherit drops the inherited entries it had) */
        }
        DWORD e = set_named(path, csi, o, g, d);
        if (cur) LocalFree(cur);
        if (fn && (*invoke == 2 || (*invoke == 3 && e))) {
            fn(path, e, invoke, args, !e);
            if (*invoke == 4) go = FALSE;
        }
        if (go && (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & 0x400 /* FILE_ATTRIBUTE_REPARSE_POINT */))
            go = tree_reset(path, cap, si, o, g, keep, fn, invoke, args);
        path[len] = 0;
    } while (go && FindNextFileW(f, &fd));
    FindClose(f);
    return go;
}

WINADVAPI DWORD WINAPI TreeResetNamedSecurityInfoW(LPWSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION si, PSID o, PSID g,
                                                   PACL d, PACL s, BOOL keep, tree_progress_t fn, DWORD invoke, PVOID args)
{
    (void)s;
    if (!name) return ERROR_INVALID_PARAMETER;
    if (t != SE_FILE_OBJECT) return SetNamedSecurityInfoW(name, t, si, o, g, d, s);
    DWORD e = set_named(name, si, o, g, d);
    if (fn && (invoke == 2 || (invoke == 3 && e))) {
        fn(name, e, &invoke, args, !e);
        if (invoke == 4) return e;
    }
    if (e) return e;
    DWORD attr = GetFileAttributesW(name);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return ERROR_SUCCESS;
    WCHAR *path = LocalAlloc(LMEM_FIXED, 32768 * sizeof(WCHAR));
    if (!path) return ERROR_NOT_ENOUGH_MEMORY;
    SIZE_T n = (SIZE_T)lstrlenW(name);
    if (n >= 32767) { LocalFree(path); return ERROR_FILENAME_EXCED_RANGE; }
    memcpy(path, name, (n + 1) * sizeof(WCHAR));
    while (n > 0 && (path[n - 1] == '\\' || path[n - 1] == '/')) path[--n] = 0;
    tree_reset(path, 32768, si, o, g, keep, fn, &invoke, args);
    LocalFree(path);
    return ERROR_SUCCESS;
}

WINADVAPI DWORD WINAPI SetSecurityInfo(HANDLE h, SE_OBJECT_TYPE t, SECURITY_INFORMATION si, PSID o, PSID g, PACL d, PACL s)
{
    (void)s;                                /* (SACLs are not kept) */
    if (t == SE_WINDOW_OBJECT) return ERROR_SUCCESS;    /* (see GetSecurityInfo) */
    return (si & 7) ? set_parts(h, si, o, g, d, (si & PROTECTED_DACL_SECURITY_INFORMATION) ? SE_DACL_PROTECTED : 0) : ERROR_SUCCESS;
}

WINADVAPI BOOL WINAPI GetFileSecurityW(LPCWSTR name, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd, DWORD n, LPDWORD need)
{
    HANDLE h = open_named(name, si, FALSE);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    ULONG len = 0;
    NTSTATUS s = NtQuerySecurityObject(h, si & 7, sd, n, &len);
    CloseHandle(h);
    *need = len;
    if (!NT_SUCCESS(s)) { SetLastError(RtlNtStatusToDosError(s)); return FALSE; }
    return TRUE;
}

WINADVAPI BOOL WINAPI SetFileSecurityW(LPCWSTR name, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd)
{
    if (!(si & 7)) return GetFileAttributesW(name) != INVALID_FILE_ATTRIBUTES;
    HANDLE h = open_named(name, si, TRUE);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    NTSTATUS s = NtSetSecurityObject(h, si & 7, sd);
    CloseHandle(h);
    if (!NT_SUCCESS(s)) { SetLastError(RtlNtStatusToDosError(s)); return FALSE; }
    return TRUE;
}

/* -----------------------------------------------------------------------
 * Credentials: none stored
 * ----------------------------------------------------------------------- */
WINADVAPI BOOL WINAPI CredReadW(LPCWSTR target, DWORD type, DWORD flags, PVOID *cred)
{
    (void)target; (void)type; (void)flags;
    *cred = 0;
    SetLastError(1168 /* ERROR_NOT_FOUND */);
    return FALSE;
}

WINADVAPI BOOL WINAPI CredWriteW(PVOID cred, DWORD flags)
{
    (void)cred; (void)flags;
    SetLastError(1312 /* ERROR_NO_SUCH_LOGON_SESSION: no credential store */);
    return FALSE;
}

WINADVAPI BOOL WINAPI CredDeleteW(LPCWSTR target, DWORD type, DWORD flags) { (void)target; (void)type; (void)flags; SetLastError(1168); return FALSE; }
WINADVAPI BOOL WINAPI CredEnumerateW(LPCWSTR filter, DWORD flags, DWORD *n, PVOID **creds) { (void)filter; (void)flags; *n = 0; *creds = 0; SetLastError(1168); return FALSE; }
WINADVAPI VOID WINAPI CredFree(PVOID p) { LocalFree(p); }

/* -----------------------------------------------------------------------
 * LSA policy: a standalone machine (workgroup WORKGROUP) whose account
 * domain is NOVAOS (S-1-5-21-1000-2000-3000), where the user's account
 * lives.  Account rights and private data cannot be changed.
 * ----------------------------------------------------------------------- */
#define STATUS_ACCESS_DENIED_ ((NTSTATUS)0xC0000022L)
#define STATUS_INVALID_HANDLE_ ((NTSTATUS)0xC0000008L)
#define STATUS_INVALID_PARAMETER_ ((NTSTATUS)0xC000000DL)
#define STATUS_OBJECT_NAME_NOT_FOUND_ ((NTSTATUS)0xC0000034L)
#define STATUS_NONE_MAPPED_ ((NTSTATUS)0xC0000073L)
typedef PVOID LSA_HANDLE, *PLSA_HANDLE;
typedef struct { USHORT Length, MaximumLength; PWSTR Buffer; } LSA_US;
static const BYTE g_domain_sid[] = { 1, 4, 0, 0, 0, 0, 0, 5, 21, 0, 0, 0, 0xE8, 3, 0, 0, 0xD0, 7, 0, 0, 0xB8, 0x0B, 0, 0 };
static int g_lsa_policy;                                /* what a policy handle points at */

WINADVAPI NTSTATUS WINAPI LsaOpenPolicy(PVOID system, PVOID attrs, ACCESS_MASK access, PLSA_HANDLE h)
{
    (void)system; (void)attrs;
    if (!h) return STATUS_INVALID_PARAMETER_;
    /* reading is allowed; changing the policy is not */
    if (access & (0x00000020 | 0x00000040 | 0x00000080 | 0x00000100 | 0x00000200 | 0x00000400 | 0x00000800 | 0x00001000)) {
        *h = 0;
        return STATUS_ACCESS_DENIED_;
    }
    *h = &g_lsa_policy;
    return 0;
}
WINADVAPI NTSTATUS WINAPI LsaClose(LSA_HANDLE h) { return h ? 0 : STATUS_INVALID_HANDLE_; }
WINADVAPI NTSTATUS WINAPI LsaFreeMemory(PVOID p) { if (p) HeapFree(GetProcessHeap(), 0, p); return 0; }
WINADVAPI NTSTATUS WINAPI LsaAddAccountRights(LSA_HANDLE h, PSID sid, PVOID rights, ULONG n) { (void)h; (void)sid; (void)rights; (void)n; return STATUS_ACCESS_DENIED_; }
WINADVAPI NTSTATUS WINAPI LsaRemoveAccountRights(LSA_HANDLE h, PSID sid, BOOLEAN all, PVOID rights, ULONG n) { (void)h; (void)sid; (void)all; (void)rights; (void)n; return STATUS_ACCESS_DENIED_; }
WINADVAPI NTSTATUS WINAPI LsaEnumerateAccountRights(LSA_HANDLE h, PSID sid, PVOID *rights, PULONG n) { (void)h; (void)sid; if (rights) *rights = 0; if (n) *n = 0; return STATUS_OBJECT_NAME_NOT_FOUND_; }

/* Put @s as an LSA_UNICODE_STRING at @us, its characters at *@tail */
static void lsa_str(LSA_US *us, const char *s, BYTE **tail)
{
    WCHAR *w = (WCHAR *)*tail;
    int n = s ? (int)strlen_(s) : 0;
    for (int i = 0; i < n; i++) w[i] = (WCHAR)(BYTE)s[i];
    w[n] = 0;
    us->Buffer = w;
    us->Length = (USHORT)(2 * n);
    us->MaximumLength = (USHORT)(2 * n + 2);
    *tail += 2 * n + 2;
}

WINADVAPI NTSTATUS WINAPI LsaQueryInformationPolicy(LSA_HANDLE h, int cls, PVOID *buf)
{
    if (!h || !buf) return STATUS_INVALID_HANDLE_;
    *buf = 0;
    BYTE *b = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 512);
    if (!b) return (NTSTATUS)0xC0000017L;
    BYTE *tail = b + 96;
    switch (cls) {
    case 3:                                             /* PolicyPrimaryDomainInformation: { Name, Sid } */
        lsa_str((LSA_US *)b, "WORKGROUP", &tail);
        *(PSID *)(b + sizeof(LSA_US)) = 0;              /* no domain: not a member of one */
        break;
    case 5: {                                           /* PolicyAccountDomainInformation: { DomainName, DomainSid } */
        lsa_str((LSA_US *)b, "KANDAKA", &tail);
        memcpy(tail, g_domain_sid, sizeof(g_domain_sid));
        *(PSID *)(b + sizeof(LSA_US)) = tail;
        break;
    }
    case 12: {                                          /* PolicyDnsDomainInformation */
        /* { Name, DnsDomainName, DnsForestName, GUID DomainGuid, PSID Sid } */
        lsa_str((LSA_US *)b, "WORKGROUP", &tail);
        lsa_str((LSA_US *)(b + sizeof(LSA_US)), "", &tail);
        lsa_str((LSA_US *)(b + 2 * sizeof(LSA_US)), "", &tail);
        *(PSID *)(b + 3 * sizeof(LSA_US) + 16) = 0;
        break;
    }
    default:
        HeapFree(GetProcessHeap(), 0, b);
        return STATUS_INVALID_PARAMETER_;
    }
    *buf = b;
    return 0;
}

/* LsaLookupSids: LSA_REFERENCED_DOMAIN_LIST and LSA_TRANSLATED_NAME for each SID */
WINADVAPI NTSTATUS WINAPI LsaLookupSids(LSA_HANDLE h, ULONG n, PSID *sids, PVOID *domains, PVOID *names)
{
    (void)h;
    typedef struct { LSA_US Name; PSID Sid; } TRUST;
    typedef struct { ULONG Entries; TRUST *Domains; } DOMLIST;
    typedef struct { SID_NAME_USE Use; LSA_US Name; LONG DomainIndex; } NAME;
    DOMLIST *dl = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(DOMLIST) + n * (sizeof(TRUST) + 160));
    NAME *nm = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n * (sizeof(NAME) + 160) + 8);
    if (!dl || !nm) { HeapFree(GetProcessHeap(), 0, dl); HeapFree(GetProcessHeap(), 0, nm); return (NTSTATUS)0xC0000017L; }
    dl->Domains = (TRUST *)(dl + 1);
    BYTE *dtail = (BYTE *)(dl->Domains + n), *ntail = (BYTE *)(nm + n);
    ULONG mapped = 0;
    for (ULONG i = 0; i < n; i++) {
        const char *d;
        SID_NAME_USE u;
        const char *name = account_of(sids[i], &d, &u);
        nm[i].DomainIndex = -1;
        if (!name) { nm[i].Use = 8; /* SidTypeUnknown */ continue; }
        mapped++;
        nm[i].Use = u;
        lsa_str(&nm[i].Name, name, &ntail);
        ULONG k = 0;
        for (; k < dl->Entries; k++) {
            const WCHAR *w = dl->Domains[k].Name.Buffer;
            int j = 0;
            while (d[j] && w[j] == (WCHAR)(BYTE)d[j]) j++;
            if (!d[j] && !w[j]) break;
        }
        if (k == dl->Entries) {
            lsa_str(&dl->Domains[k].Name, d, &dtail);
            dl->Domains[k].Sid = 0;
            dl->Entries++;
        }
        nm[i].DomainIndex = (LONG)k;
    }
    *domains = dl;
    *names = nm;
    return !mapped ? STATUS_NONE_MAPPED_ : mapped < n ? (NTSTATUS)0x00000107L /* SOME_NOT_MAPPED */ : 0;
}

/* Private data (stored passwords): there is none, and none can be stored */
WINADVAPI NTSTATUS WINAPI LsaRetrievePrivateData(LSA_HANDLE h, PVOID key, PVOID *data) { (void)h; (void)key; if (data) *data = 0; return STATUS_OBJECT_NAME_NOT_FOUND_; }
WINADVAPI NTSTATUS WINAPI LsaStorePrivateData(LSA_HANDLE h, PVOID key, PVOID data) { (void)h; (void)key; (void)data; return STATUS_ACCESS_DENIED_; }

/* EFS: file encryption is not available */
WINADVAPI BOOL WINAPI EncryptFileW(LPCWSTR name) { (void)name; SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
WINADVAPI BOOL WINAPI DecryptFileW(LPCWSTR name, DWORD r) { (void)name; (void)r; SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
WINADVAPI BOOL WINAPI EncryptFileA(LPCSTR name) { (void)name; SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
WINADVAPI BOOL WINAPI DecryptFileA(LPCSTR name, DWORD r) { (void)name; (void)r; SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
WINADVAPI ULONG WINAPI LsaNtStatusToWinError(NTSTATUS s) { return RtlNtStatusToDosError(s); }

/* AddAce: ACEs already built (@list, @n bytes) go at the end of the ACL */
WINADVAPI BOOL WINAPI AddAce(PACL acl, DWORD rev, DWORD start, LPVOID list, DWORD n)
{
    (void)rev; (void)start;
    DWORD at = acl_used(acl), count = 0;
    if (at + n > acl->AclSize) { SetLastError(1344 /* ERROR_ALLOTTED_SPACE_EXCEEDED */); return FALSE; }
    for (DWORD o = 0; o + sizeof(ACE_HEADER) <= n; count++) {
        WORD sz = ((ACE_HEADER *)((BYTE *)list + o))->AceSize;
        if (sz < sizeof(ACE_HEADER)) break;
        o += sz;
    }
    memcpy((BYTE *)acl + at, list, n);
    acl->AceCount = (WORD)(acl->AceCount + count);
    return TRUE;
}

static BOOL a_to_w(LPCSTR a, WCHAR *w, int cap)
{
    if (!a) return FALSE;
    return MultiByteToWideChar(CP_ACP, 0, a, -1, w, cap) > 0;
}
WINADVAPI BOOL WINAPI GetFileSecurityA(LPCSTR name, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd, DWORD n, LPDWORD need)
{
    WCHAR w[MAX_PATH];
    if (!a_to_w(name, w, MAX_PATH)) { SetLastError(ERROR_INVALID_NAME); return FALSE; }
    return GetFileSecurityW(w, si, sd, n, need);
}
WINADVAPI BOOL WINAPI SetFileSecurityA(LPCSTR name, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd)
{
    WCHAR w[MAX_PATH];
    if (!a_to_w(name, w, MAX_PATH)) { SetLastError(ERROR_INVALID_NAME); return FALSE; }
    return SetFileSecurityW(w, si, sd);
}
WINADVAPI BOOL WINAPI SetKernelObjectSecurity(HANDLE h, SECURITY_INFORMATION si, PSECURITY_DESCRIPTOR sd)
{
    NTSTATUS st = NtSetSecurityObject(h, si, sd);
    if (!NT_SUCCESS(st)) { SetLastError(RtlNtStatusToDosError(st)); return FALSE; }
    return TRUE;
}

WINADVAPI BOOL WINAPI GetSecurityDescriptorSacl(PSECURITY_DESCRIPTOR sd, LPBOOL present, PACL *acl, LPBOOL defaulted)
{
    SECURITY_DESCRIPTOR *s = sd;
    *present = (s->Control & 0x0010 /* SE_SACL_PRESENT */) != 0;
    *acl = *present ? sd_part(sd, 2) : 0;
    if (defaulted) *defaulted = (s->Control & 0x0020) != 0;
    return TRUE;
}

/* Private object security: the new object's descriptor is a self-relative
 * copy of the creator's (no inheritance from the parent: NovaOS's own
 * objects carry no ACLs to inherit) */
WINADVAPI BOOL WINAPI CreatePrivateObjectSecurityEx(PSECURITY_DESCRIPTOR parent, PSECURITY_DESCRIPTOR creator,
                                                    PSECURITY_DESCRIPTOR *out, GUID *type, BOOL container,
                                                    ULONG flags, HANDLE token, PGENERIC_MAPPING map)
{
    (void)parent; (void)type; (void)container; (void)flags; (void)token; (void)map;
    if (!out) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    SECURITY_DESCRIPTOR empty;
    if (!creator) {
        InitializeSecurityDescriptor(&empty, 1);
        creator = &empty;
    }
    DWORD n = 0;
    if (((SECURITY_DESCRIPTOR *)creator)->Control & SE_SELF_RELATIVE) n = GetSecurityDescriptorLength(creator);
    else MakeSelfRelativeSD(creator, 0, &n);
    PSECURITY_DESCRIPTOR sd = n ? HeapAlloc(GetProcessHeap(), 0, n) : 0;
    if (!sd) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    if (((SECURITY_DESCRIPTOR *)creator)->Control & SE_SELF_RELATIVE) memcpy(sd, creator, n);
    else if (!MakeSelfRelativeSD(creator, sd, &n)) { HeapFree(GetProcessHeap(), 0, sd); return FALSE; }
    *out = sd;
    return TRUE;
}
WINADVAPI BOOL WINAPI CreatePrivateObjectSecurity(PSECURITY_DESCRIPTOR parent, PSECURITY_DESCRIPTOR creator,
                                                  PSECURITY_DESCRIPTOR *out, BOOL container, HANDLE token, PGENERIC_MAPPING map)
{
    return CreatePrivateObjectSecurityEx(parent, creator, out, 0, container, 0, token, map);
}
WINADVAPI BOOL WINAPI DestroyPrivateObjectSecurity(PSECURITY_DESCRIPTOR *sd)
{
    if (sd && *sd) { HeapFree(GetProcessHeap(), 0, *sd); *sd = 0; }
    return TRUE;
}

/* Credentials, ANSI forms: none stored either */
WINADVAPI BOOL WINAPI CredReadA(LPCSTR target, DWORD type, DWORD flags, PVOID *cred) { (void)target; return CredReadW(0, type, flags, cred); }
WINADVAPI BOOL WINAPI CredWriteA(PVOID cred, DWORD flags) { return CredWriteW(cred, flags); }
WINADVAPI BOOL WINAPI CredDeleteA(LPCSTR target, DWORD type, DWORD flags) { (void)target; return CredDeleteW(0, type, flags); }
