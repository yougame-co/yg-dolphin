// omc-mm runs the reference matchmaker and its results log.
//
//	omc-mm -url https://mm.example:7400 -tls-cert server.crt -tls-key server.key -listen :7400 -udp :7401 -dir ./state
//
// The matchmaker's Ed25519 key is made on first start in <dir>/matchmaker.key (mode 0600) and never leaves
// this machine; issuer.json publishes its public half. Game declarations are <dir>/declarations/*.json.
package main

import (
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"flag"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"

	"github.com/yougame-co/omc/matchmaker/mm"
)

func key(path string) ed25519.PrivateKey {
	if b, err := os.ReadFile(path); err == nil && len(b) == ed25519.SeedSize {
		return ed25519.NewKeyFromSeed(b)
	}
	seed := make([]byte, ed25519.SeedSize)
	if _, err := rand.Read(seed); err != nil {
		log.Fatal(err)
	}
	if err := os.WriteFile(path, seed, 0o600); err != nil {
		log.Fatal(err)
	}
	return ed25519.NewKeyFromSeed(seed)
}

func main() {
	url := flag.String("url", "", "this matchmaker's public base URL (requests are signed over it)")
	listen := flag.String("listen", ":7400", "HTTPS address")
	cert := flag.String("tls-cert", "", "TLS certificate chain file")
	tlsKey := flag.String("tls-key", "", "TLS private key file")
	udp := flag.String("udp", ":7401", "UDP address for address probes")
	probe := flag.String("probe", "", "probe address players use (default: the URL's host with the -udp port)")
	name := flag.String("name", "", "matchmaker name in tickets (default: the URL's host)")
	dir := flag.String("dir", ".", "state folder: key, declarations/, results.log")
	alias := flag.String("alias", "", "other base URLs this host answers on, comma separated (e.g. a LAN address)")
	relay := flag.String("relay", "", "the relay's address go names, ip:port (docs/RELAY.md); empty: no relay")
	relaySecret := flag.String("relay-secret-file", "", "file holding the secret shared with the relay (text, trimmed)")
	flag.Parse()
	if !strings.HasPrefix(*url, "https://") || *cert == "" || *tlsKey == "" {
		log.Fatal("session secrets require HTTPS/WSS: provide -url https://... -tls-cert and -tls-key")
	}
	*url = strings.TrimRight(*url, "/")
	host := strings.TrimPrefix(*url, "https://")
	h, _, err := net.SplitHostPort(host)
	if err != nil {
		h = host
	}
	if *name == "" {
		*name = h
	}
	if *probe == "" {
		_, p, _ := net.SplitHostPort(*udp)
		*probe = net.JoinHostPort(h, p)
	}
	os.MkdirAll(*dir, 0o700)
	k := key(filepath.Join(*dir, "matchmaker.key"))
	decls := map[string]*mm.Declaration{}
	files, _ := filepath.Glob(filepath.Join(*dir, "declarations", "*.json"))
	for _, f := range files {
		b, _ := os.ReadFile(f)
		var d mm.Declaration
		if err := json.Unmarshal(b, &d); err != nil || d.Game == "" {
			log.Printf("skipping %s: %v", f, err)
			continue
		}
		sum := sha256.Sum256(b)
		decls[d.Game], decls[hex.EncodeToString(sum[:])] = &d, &d
		log.Printf("declaration %s (%x)", d.Game, sum[:8])
	}
	res, err := mm.NewResults(filepath.Join(*dir, "results.log"), k.Public().(ed25519.PublicKey))
	if err != nil {
		log.Fatal(err)
	}
	var aliases []string
	for _, a := range strings.Split(*alias, ",") {
		if a = strings.TrimRight(strings.TrimSpace(a), "/"); a != "" {
			if !strings.HasPrefix(a, "https://") {
				log.Fatal("session secrets require HTTPS aliases")
			}
			aliases = append(aliases, a)
		}
	}
	var rs []byte
	if *relay != "" {
		b, err := os.ReadFile(*relaySecret)
		if err != nil {
			log.Fatal("-relay-secret-file: ", err)
		}
		if rs = []byte(strings.TrimSpace(string(b))); len(rs) < 16 || len(rs) > 64 {
			log.Fatal("the relay secret must be 16 to 64 bytes")
		}
	}
	s := mm.New(mm.Config{URL: *url, Aliases: aliases, Name: *name, ProbeAddr: *probe, Key: k, Decls: decls,
		Results: res, RelayAddr: *relay, RelaySecret: rs})
	ua, err := net.ResolveUDPAddr("udp4", *udp)
	if err != nil {
		log.Fatal(err)
	}
	uc, err := net.ListenUDP("udp4", ua)
	if err != nil {
		log.Fatal(err)
	}
	go s.ServeUDP(uc)
	go s.Run(context.Background())
	log.Printf("matchmaker %s on %s, probes %s, relay %q", *url, *listen, *probe, *relay)
	log.Fatal(http.ListenAndServeTLS(*listen, *cert, *tlsKey, s.Handler()))
}
