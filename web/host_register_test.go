package web

import (
	"errors"
	"testing"
)

func TestRegistrationFailure(t *testing.T) {
	exit := errors.New("exit status 1")
	out := "[INFO] connecting\n[FATAL] ❌ Registration failed: server từ chối: UUID (mã 0x02)\nmore\n"
	if got := registrationFailure(out, exit); got != "server từ chối: UUID (mã 0x02)" {
		t.Fatalf("got %q", got)
	}
	if got := registrationFailure("", exit); got != "exit status 1 (xem log dronebridge)" {
		t.Fatalf("got %q", got)
	}
}
