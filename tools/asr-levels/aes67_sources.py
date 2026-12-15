import socket, struct, time, collections, re
IFACE = "10.8.90.10"
def listen(group, port, secs, maxpk=None):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("", port))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, socket.inet_aton(group) + socket.inet_aton(IFACE))
    s.settimeout(0.5)
    src = collections.Counter(); pkts = []
    t0 = time.time()
    while time.time() - t0 < secs:
        try:
            d, a = s.recvfrom(65535)
        except socket.timeout:
            continue
        src[a[0]] += 1
        if maxpk and len(pkts) < maxpk: pkts.append((a[0], d))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_DROP_MEMBERSHIP, socket.inet_aton(group) + socket.inet_aton(IFACE))
    s.close()
    return src, pkts
print("== RTP flows SIPServer receives (rx-address, port 5004):")
for i in range(1, 9):
    g = "239.69.0.%d" % i
    src, _ = listen(g, 5004, 2)
    print("  %-12s %s" % (g, dict(src) if src else "no packets seen"))
print("== SAP announcements (239.255.255.255:9875, 35 s):")
src, pkts = listen("239.255.255.255", 9875, 35, maxpk=400)
seen = {}
for ip, d in pkts:
    txt = d.decode("latin-1", "replace")
    name = re.search(r"\ns=([^\r\n]*)", txt); conn = re.search(r"\nc=IN IP4 ([0-9.]+)", txt); org = re.search(r"\no=\S+ \S+ \S+ IN IP4 ([0-9.]+)", txt)
    key = (ip, name.group(1) if name else "?", conn.group(1) if conn else "?")
    seen[key] = org.group(1) if org else "?"
for (ip, name, c), o in sorted(seen.items(), key=lambda k: k[0][2]):
    print("  from %-14s session '%s' -> multicast %s (origin %s)" % (ip, name, c, o))
