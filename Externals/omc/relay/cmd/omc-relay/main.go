// omc-relay: the OMC relay (docs/RELAY.md). The secret it shares with the matchmaker comes from a file,
// 16 to 64 bytes, and is never printed.
//
// SPDX-License-Identifier: MIT OR Apache-2.0
package main

import (
	"flag"
	"log"
	"net"
	"os"
	"strings"

	"github.com/yougame-co/omc/relay"
)

func main() {
	addr := flag.String("udp", ":7402", "UDP address to relay on")
	secretFile := flag.String("secret-file", "", "file holding the secret shared with the matchmaker")
	flag.Parse()
	secret, err := os.ReadFile(*secretFile)
	if err != nil {
		log.Fatal("omc-relay: -secret-file: ", err)
	}
	secret = []byte(strings.TrimSpace(string(secret)))
	if len(secret) < 16 || len(secret) > 64 {
		log.Fatal("omc-relay: the secret must be 16 to 64 bytes")
	}
	ua, err := net.ResolveUDPAddr("udp4", *addr)
	if err != nil {
		log.Fatal(err)
	}
	c, err := net.ListenUDP("udp4", ua)
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("omc-relay on %s", c.LocalAddr())
	log.Fatal(relay.New(secret).Serve(c))
}
