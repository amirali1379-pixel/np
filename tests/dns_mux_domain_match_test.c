#include <assert.h>
#include <stdio.h>
#include "../DNSM-C/dns_mux/windivert_dns_mux_domain_match.h"

int main(void)
{
    assert(DnsMuxDomainMatches("example.com", "example.com"));
    assert(DnsMuxDomainMatches("API.Example.COM", "example.com"));
    assert(DnsMuxDomainMatches("a.b.example.com", "*.example.com"));
    assert(DnsMuxDomainMatches("example.com.", ".example.com"));
    assert(!DnsMuxDomainMatches("notexample.com", "example.com"));
    assert(!DnsMuxDomainMatches("example.com.attacker.test", "example.com"));
    assert(!DnsMuxDomainMatches("evil-example.com", "example.com"));
    assert(!DnsMuxDomainMatches("example.net", "example.com"));
    assert(!DnsMuxDomainMatches("example.com", ""));
    assert(!DnsMuxDomainMatches(NULL, "example.com"));
    puts("PASS: DNS domain rules require exact or label-boundary suffix matches");
    return 0;
}
