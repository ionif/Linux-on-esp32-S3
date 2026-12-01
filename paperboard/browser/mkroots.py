#!/usr/bin/env python3
# mkroots.py - pick the root certificates `browse` trusts out of a full CA bundle.
#   mkroots.py /etc/ssl/cert.pem > roots.pem
# mbedTLS parses every certificate in its CA file into RAM (~2 KB each): a full bundle (~140 roots)
# would cost ~300 KB per connection on a board with ~1.5 MB free. These roots sign most of the web
# (Let's Encrypt, Google, DigiCert, Sectigo, GlobalSign, Amazon, Microsoft, Entrust, GoDaddy, SSL.com).
# A site signed by another root fails with a certificate error; add its root's CN here.
import re
import subprocess
import sys

WANT = [
    "ISRG Root X1", "ISRG Root X2",
    "GTS Root R1", "GTS Root R2", "GTS Root R3", "GTS Root R4", "GlobalSign Root CA", "GlobalSign",
    "DigiCert Global Root CA", "DigiCert Global Root G2", "DigiCert Global Root G3",
    "DigiCert High Assurance EV Root CA", "DigiCert TLS RSA4096 Root G5",
    "USERTrust RSA Certification Authority", "USERTrust ECC Certification Authority",
    "Amazon Root CA 1", "Amazon Root CA 3", "Starfield Services Root Certificate Authority - G2",
    "Microsoft RSA Root Certificate Authority 2017", "Microsoft ECC Root Certificate Authority 2017",
    "Entrust Root Certification Authority - G2", "Go Daddy Root Certificate Authority - G2",
    "SSL.com Root Certification Authority RSA", "Certum Trusted Network CA",
]


def main():
    pems = re.findall(r"-----BEGIN CERTIFICATE-----.+?-----END CERTIFICATE-----", open(sys.argv[1]).read(), re.S)
    found = {}
    for pem in pems:
        subj = subprocess.run(["openssl", "x509", "-noout", "-subject", "-nameopt", "multiline"],
                              input=pem, capture_output=True, text=True).stdout
        cn = re.search(r"commonName\s*=\s*(.+)", subj)
        ou = re.search(r"organizationalUnitName\s*=\s*(.+)", subj)
        name = cn.group(1).strip() if cn else ""
        if name == "GlobalSign" and ou:   # GlobalSign R3 etc. are all CN=GlobalSign
            name = "GlobalSign"
        if name in WANT:
            found.setdefault(name, []).append(pem)
    out = ["# Root certificates for browse (paperboard/browser/mkroots.py). Public CA certificates."]
    for name in WANT:
        for pem in found.get(name, []):
            out.append("# " + name)
            out.append(pem)
    missing = [n for n in WANT if n not in found]
    print("\n".join(out))
    print(f"mkroots: {sum(len(v) for v in found.values())} certificates; missing: {missing}", file=sys.stderr)


main()
