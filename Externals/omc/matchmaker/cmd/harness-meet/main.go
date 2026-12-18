// harness-meet: a toy game harness, as Brawl Online's: it listens for omc-client -harness (newline JSON), shows
// omc_code, and on a matched omc_match starts examples/meet with the same environment -run would give it.
// For testing the harness path end to end; see matchmaker/README.md "Private matches".
package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"net"
	"os"
	"os/exec"
	"runtime"
	"strings"
)

func main() {
	listen := flag.String("listen", "127.0.0.1:7499", "harness address omc-client -harness dials")
	run := flag.String("run", "", "meet command to start with the match")
	flag.Parse()
	ln, err := net.Listen("tcp", *listen)
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("harness on %s", ln.Addr())
	for {
		c, err := ln.Accept()
		if err != nil {
			log.Fatal(err)
		}
		line, err := bufio.NewReader(c).ReadBytes('\n')
		var m map[string]any
		if err != nil || json.Unmarshal(line, &m) != nil {
			c.Close()
			continue
		}
		reply := func(ok bool, result, e any) {
			b, _ := json.Marshal(map[string]any{"id": m["id"], "ok": ok, "result": result, "error": e})
			c.Write(append(b, '\n'))
		}
		switch {
		case m["cmd"] == "omc_code":
			fmt.Printf("harness: code %v\n", m["code"])
			reply(true, map[string]any{}, nil)
			c.Close()
		case m["cmd"] == "omc_code_error":
			fmt.Printf("harness: code error %v: %v\n", m["reason"], m["error"])
			reply(true, map[string]any{}, nil)
			c.Close()
		case m["cmd"] == "omc_match" && m["matchmade"] == true && m["code"] == nil:
			reply(true, map[string]any{}, nil)
			s := func(k string) string {
				if v, ok := m[k]; ok && v != nil {
					return fmt.Sprint(v)
				}
				return ""
			}
			fmt.Printf("harness: ticket %d bytes, id %s\n", len(s("ticket"))/2, s("ticket_id"))
			peers := strings.Split(s("peers"), ",") // comma list, as OMC_PEERS
			if s("peers") == "" {
				peers = nil
			}
			ident := "set"
			if s("identity") == "" {
				ident = "missing"
			}
			fmt.Printf("harness: omc_match machine %s, peers %v, relay %q, identity %s\n", s("machine"), peers, s("relay"), ident)
			env := []string{"OMC_SECRET=" + s("secret"), "OMC_MACHINE=" + s("machine"), "OMC_UDP_PORT=" + s("udp_port"),
				"OMC_TICKET_ID=" + s("ticket_id"), "OMC_PEERS=" + strings.Join(peers, ","), "OMC_IDENTITY=" + s("identity"),
				"OMC_DIDNT_START=" + s("didnt_start")}
			if s("relay") != "" {
				env = append(env, "OMC_RELAY="+s("relay"), "OMC_RELAY_KEY="+s("relay_key"))
			}
			cmd := exec.Command("sh", "-c", *run)
			if runtime.GOOS == "windows" {
				cmd = exec.Command("cmd", "/C", *run)
			}
			cmd.Env, cmd.Stdout, cmd.Stderr = append(os.Environ(), env...), os.Stdout, os.Stderr
			err := cmd.Run()
			c.Close()
			if err != nil {
				log.Fatalf("meet: %v", err)
			}
			os.Exit(0)
		default:
			reply(false, nil, "toy harness plays matched omc_match only")
			c.Close()
		}
	}
}
