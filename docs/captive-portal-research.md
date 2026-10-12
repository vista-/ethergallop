# Captive portal detection: research note

## Source facts

- [RFC 8910](https://www.rfc-editor.org/rfc/rfc8910.html) defines DHCPv4 Captive-Portal option 114 (Section 4.1). The option carries a URI; the special value `urn:ietf:params:capport:unrestricted` signals unrestricted access. Otherwise, the advertised URI is normally the Captive Portal API URI defined by [RFC 8908](https://www.rfc-editor.org/rfc/rfc8908.html).
- RFC 8908 defines that API as HTTPS-only and its response as JSON containing a `captive` boolean (Sections 3–4). **This implementation will not call the API**, per the requested behavior.
- Microsoft's [NCSI FAQ](https://learn.microsoft.com/en-us/windows-server/networking/ncsi/ncsi-frequently-asked-questions) documents the probe `http://www.msftconnecttest.com/connecttest.txt`: expected success is HTTP 200 with the payload `Microsoft Connect Test`. It describes redirects/non-200 responses and unexpected HTTP 200 content as hotspot/probe failure indicators. This is Microsoft's probe behavior, not a universal captive-portal standard.
- The live [Apple probe endpoint](https://captive.apple.com/hotspot-detect.html) currently returns HTTP 200 with `<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>`. Treat this as a vendor probe endpoint, not a normative or universal standard; no additional Apple-spec behavior is assumed.

## Detection decisions

Run detection **after the gateway ping and before the remaining checks**:

1. Inspect DHCPv4 option 114. If present and exactly `urn:ietf:params:capport:unrestricted`, classify as not captive. Any other present value classifies as captive; do not fetch its URI or call the API.
2. If option 114 is absent, issue HTTP probes to Apple's endpoint and Microsoft's `connecttest.txt` endpoint. Expected response means normal; a redirect or unexpected response means captive. A network error or timeout means unknown, not captive.
3. On a positive captive result, end the pass, retain and report partial results plus captive status. For unknown or not-captive, continue the remaining checks. Record the resulting status.

## Suggested plan and limitation

Implement option inspection first, then the two fallback probes and three-way status handling (`captive`, `not captive`, `unknown`); exercise each branch, including timeout and redirect cases. These heuristics can produce false positives when a probe path is down, intercepted by a proxy, or its expected content changes. Probe failure alone is therefore unknown; only a received redirect or unexpected response is treated as captive under these decisions.
