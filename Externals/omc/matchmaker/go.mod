module github.com/yougame-co/omc/matchmaker

go 1.27.4

require (
	github.com/coder/websocket v1.8.12
	github.com/yougame-co/omc/relay v0.0.0
)

replace github.com/yougame-co/omc/relay => ../relay
