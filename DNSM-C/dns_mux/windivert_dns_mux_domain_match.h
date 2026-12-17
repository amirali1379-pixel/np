#ifndef DNSMUX_DOMAIN_MATCH_H
#define DNSMUX_DOMAIN_MATCH_H

#include <stddef.h>

/* Match a DNS name against an exact domain or a parent-domain suffix.
 * Examples: api.example.com matches example.com; notexample.com and
 * example.com.attacker.test do not. A leading "*." or "." is accepted
 * as an explicit suffix notation. ASCII DNS names are case-insensitive. */
static __inline int DnsMuxDomainMatches(const char *domain, const char *rule)
{
    size_t domain_len = 0;
    size_t rule_len = 0;
    const char *suffix;
    size_t i;

    if (!domain || !rule) return 0;
    if (rule[0] == '*' && rule[1] == '.') rule += 2;
    else if (rule[0] == '.') rule++;

    domain_len = 0;
    while (domain[domain_len]) domain_len++;
    rule_len = 0;
    while (rule[rule_len]) rule_len++;

    if (domain_len && domain[domain_len - 1] == '.') domain_len--;
    if (rule_len && rule[rule_len - 1] == '.') rule_len--;
    if (rule_len == 0 || domain_len < rule_len) return 0;

    suffix = domain + (domain_len - rule_len);
    for (i = 0; i < rule_len; i++) {
        unsigned char a = (unsigned char)suffix[i];
        unsigned char b = (unsigned char)rule[i];
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
        if (a != b) return 0;
    }

    if (domain_len == rule_len) return 1;
    return suffix > domain && suffix[-1] == '.';
}

#endif /* DNSMUX_DOMAIN_MATCH_H */
