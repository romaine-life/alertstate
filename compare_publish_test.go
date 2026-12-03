package alertstate

import (
	"bufio"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"math/rand/v2"
	"net"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/netclient"
)

// The publisher, the state files and the stop event side by side with the Rust crate
// (rust/src/compare_publish.rs). Both sides publish to a raw TCP server that answers each
// request with bytes the case scripts, so the Rust run gets exactly the answers the Go run
// got; each side records what it sent, what it said and what its file holds after each
// step. The publisher's clock is the case's, so both sides read the same times. README.md,
// Testing.

// rawReply is one scripted answer: its bytes (hex), then "close" the connection, "hang"
// until the client closes it, or "keep" it for the next request.
type rawReply struct {
	Raw   string `json:"raw"`
	After string `json:"after"`
}

type rawServer struct {
	ln       net.Listener
	mu       sync.Mutex
	replies  []rawReply
	requests []string
	done     chan struct{}
	wg       sync.WaitGroup
}

const acceptedReply = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 17\r\nConnection: close\r\n\r\n{\"id\":\"accepted\"}"

func startRaw(t *testing.T, replies []rawReply) *rawServer {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	s := &rawServer{ln: ln, replies: slices.Clone(replies), done: make(chan struct{})}
	s.wg.Add(1)
	go func() {
		defer s.wg.Done()
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			s.wg.Add(1)
			go func() { defer s.wg.Done(); s.serve(c) }()
		}
	}()
	return s
}

func (s *rawServer) addr() string { return s.ln.Addr().String() }

func (s *rawServer) close() {
	close(s.done)
	s.ln.Close()
	s.wg.Wait()
}

func (s *rawServer) take() []string {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.requests
	s.requests = nil
	return r
}

func (s *rawServer) serve(c net.Conn) {
	defer c.Close()
	go func() { <-s.done; c.Close() }()
	br := bufio.NewReader(c)
	for {
		req, ok := readRawRequest(br)
		if !ok {
			return
		}
		s.mu.Lock()
		s.requests = append(s.requests, hex.EncodeToString([]byte(strings.ReplaceAll(req, s.addr(), "<server>"))))
		reply := rawReply{Raw: hex.EncodeToString([]byte(acceptedReply)), After: "close"}
		if len(s.replies) > 0 {
			reply, s.replies = s.replies[0], s.replies[1:]
		}
		s.mu.Unlock()
		b, _ := hex.DecodeString(reply.Raw)
		c.Write(b)
		switch reply.After {
		case "keep":
			continue
		case "hang":
			io.Copy(io.Discard, br)
		}
		return
	}
}

// readRawRequest reads one request and gives it normalized: its request line, its headers
// with lower-case names sorted, and its body.
func readRawRequest(br *bufio.Reader) (string, bool) {
	line, err := br.ReadString('\n')
	if err != nil {
		return "", false
	}
	var headers []string
	length, chunked := 0, false
	for {
		h, err := br.ReadString('\n')
		if err != nil {
			return "", false
		}
		h = strings.TrimRight(h, "\r\n")
		if h == "" {
			break
		}
		name, value, _ := strings.Cut(h, ":")
		name, value = strings.ToLower(name), strings.TrimSpace(value)
		headers = append(headers, name+": "+value)
		switch name {
		case "content-length":
			length, _ = strconv.Atoi(value)
		case "transfer-encoding":
			chunked = strings.Contains(value, "chunked")
		}
	}
	var body []byte
	if chunked {
		for {
			size, err := br.ReadString('\n')
			if err != nil {
				return "", false
			}
			n, _ := strconv.ParseInt(strings.TrimSpace(size), 16, 64)
			chunk := make([]byte, n+2)
			if _, err := io.ReadFull(br, chunk); err != nil {
				return "", false
			}
			if n == 0 {
				break
			}
			body = append(body, chunk[:n]...)
		}
	} else if length > 0 {
		body = make([]byte, length)
		if _, err := io.ReadFull(br, body); err != nil {
			return "", false
		}
	}
	slices.Sort(headers)
	return strings.TrimRight(line, "\r\n") + "\n" + strings.Join(headers, "\n") + "\n\n" + string(body), true
}

var tempName = regexp.MustCompile(`\.alert-state-[0-9]+`)

// normalize puts placeholders for what differs between runs: the case's folder, the
// server's address, a temporary file's random number.
func normalize(s, dir, addr string) string {
	if dir != "" {
		s = strings.ReplaceAll(s, dir, "<dir>")
	}
	if addr != "" {
		s = strings.ReplaceAll(s, addr, "<server>")
	}
	return tempName.ReplaceAllString(s, ".alert-state-N")
}

// recorded is a file's bytes in hex, a digest of them when large, or "-" when absent.
func recorded(path string) string {
	b, err := os.ReadFile(path)
	if err != nil {
		return "-"
	}
	if len(b) > 64*1024 {
		h := sha256.Sum256(b)
		return "sha256:" + hex.EncodeToString(h[:])
	}
	return hex.EncodeToString(b)
}

type fileSetup struct {
	Kind string `json:"kind"` // file, dir or none
	Text string `json:"text,omitempty"`
}

func setUp(path string, f *fileSetup) error {
	if f == nil || f.Kind == "none" {
		return nil
	}
	if f.Kind == "dir" {
		return os.Mkdir(path, 0o755)
	}
	b, _ := hex.DecodeString(f.Text)
	return os.WriteFile(path, b, 0o600)
}

func fileText(s string) *fileSetup {
	return &fileSetup{Kind: "file", Text: hex.EncodeToString([]byte(s))}
}

type publishStep struct {
	Now      int64   `json:"now"` // Unix milliseconds
	Issues   []Issue `json:"issues"`
	Canceled bool    `json:"canceled,omitempty"`
}

type publishResult struct {
	Err      string   `json:"err"`
	File     string   `json:"file"`
	Requests []string `json:"requests"`
}

type publishCase struct {
	Name     string          `json:"name"`
	Source   string          `json:"source"`
	ExpectBy int64           `json:"expectBy"`
	File     *fileSetup      `json:"file,omitempty"`
	Token    *fileSetup      `json:"token,omitempty"`
	LockDir  bool            `json:"lock_dir,omitempty"`
	NoDir    bool            `json:"no_dir,omitempty"`
	URL      string          `json:"url"`
	Replies  []rawReply      `json:"replies"`
	Steps    []publishStep   `json:"steps"`
	Results  []publishResult `json:"results"`
}

func runPublishCase(t *testing.T, pc *publishCase) {
	root := t.TempDir()
	dir := filepath.Join(root, "state")
	if !pc.NoDir {
		if err := os.Mkdir(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := setUp(filepath.Join(dir, "published.json"), pc.File); err != nil {
			t.Fatal(err)
		}
		if pc.LockDir {
			os.Mkdir(filepath.Join(dir, "published.json.lock"), 0o755)
		}
	}
	token := filepath.Join(root, "token")
	if err := setUp(token, pc.Token); err != nil {
		t.Fatal(err)
	}
	server := startRaw(t, pc.Replies)
	defer server.close()
	var now int64
	p := Publisher{File: filepath.Join(dir, "published.json"), Source: pc.Source, TokenFile: token, ExpectBy: pc.ExpectBy,
		Client: netclient.New(netclient.Options{NoRetry: true}), Now: func() time.Time { return time.UnixMilli(now) }}
	switch pc.URL {
	case "server":
		p.URL = "http://" + server.addr()
	case "server//":
		p.URL = "http://" + server.addr() + "//"
	case "unreachable":
		p.URL = "http://127.0.0.1:1"
	case "bad":
		p.URL = "://x"
	}
	for _, st := range pc.Steps {
		now = st.Now
		ctx, cancel := context.WithCancel(context.Background())
		if st.Canceled {
			cancel()
		}
		err := p.Publish(ctx, st.Issues)
		cancel()
		r := publishResult{File: recorded(p.File), Requests: server.take()}
		if err != nil {
			r.Err = normalize(err.Error(), root, server.addr())
		}
		pc.Results = append(pc.Results, r)
	}
}

// Raw answers the cases choose from.
func httpReply(status, headers, body string) rawReply {
	return rawReply{Raw: hex.EncodeToString(fmt.Appendf(nil, "HTTP/1.1 %s\r\n%sContent-Length: %d\r\nConnection: close\r\n\r\n%s", status, headers, len(body), body)), After: "close"}
}

func publishReplies() []rawReply {
	big := strings.Repeat("x", 1024*1024+100)
	return []rawReply{
		httpReply("200 OK", "", ""),
		httpReply("200 OK", "Content-Type: application/json\r\n", `{"id":"accepted"}`),
		httpReply("202 Accepted", "", "queued"),
		httpReply("204 No Content", "", ""),
		httpReply("299 Odd", "", ""),
		httpReply("503 Service Unavailable", "", "offline\n"),
		httpReply("500 Internal Server Error", "", "boom"),
		httpReply("401 Unauthorized", "", `{"code":40101}`),
		httpReply("404 Not Found", "Content-Type: text/html\r\n", "<html>no</html>"),
		httpReply("429 Too Many Requests", "", ""),
		httpReply("199 Early", "", ""),
		httpReply("300 Multiple Choices", "", ""),
		httpReply("200 OK", "", big),
		{Raw: hex.EncodeToString([]byte("HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\nshort")), After: "close"},
		{Raw: hex.EncodeToString([]byte("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5\r\nhello\r\n0\r\n\r\n")), After: "close"},
		{Raw: hex.EncodeToString([]byte("HTTP/1.1 503 Service Unavailable\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n5\r\nhel")), After: "close"},
		{Raw: hex.EncodeToString([]byte("HTTP/1.1 302 Found\r\nLocation: /again\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")), After: "close"},
		{Raw: hex.EncodeToString([]byte("HTTP/1.1 307 Temporary Redirect\r\nLocation: /again\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")), After: "close"},
		{Raw: hex.EncodeToString([]byte("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok")), After: "keep"},
		{Raw: "", After: "close"},
		{Raw: hex.EncodeToString([]byte("garbage\r\n\r\n")), After: "close"},
	}
}

var publishedTexts = []string{
	"", "null", "{}", " ", "garbage", "[]", `{"revision":0,"current":[]}`, `{"revision":1}`, `{"revision":1,"current":null}`,
	`{"revision":1,"current":[]}`, `{"revision":1,"current":[],"pending":null}`, `{"revision":1,"current":[],"pending":[]}`,
	`{"revision":"1","current":[]}`, `{"revision":1.5,"current":[]}`, `{"Revision":5,"CURRENT":[]}`, `{"revision":1,"current":"x"}`,
	`{"revision":9223372036854775807,"current":[]}`, `{"revision":-3,"current":[]}`, "\xef\xbb\xbf{}", `{"revision":1,"current":[{"key":"a"}`,
	`{"revision":1,"current":[{"key":"a","title":"Down","severity":"warning","since":5}],"current":[]}`,
	`{"revision":1,"current":[null,{"key":"n","since":3}]}`, `{"revision":1,"current":[{"key":"\xff","title":"t","since":2}]}`,
}

var issueWords = []string{"", "", "x", "light/1", "Down", " padded  text ", "tab\there", "line\nbreak", "\x1b[31mred\x1b[0m", "é日本", "\u0085nel", "<b>&amp;</b>"}

func randomIssue(r *rand.Rand, base int64) Issue {
	w := func() string { return issueWords[r.IntN(len(issueWords))] }
	i := Issue{Key: []string{"a", "b", "c", "light/1", "disk", " a ", ""}[r.IntN(7)], Title: []string{"Down", "Slow", "", " t\tt "}[r.IntN(4)], Detail: w(),
		Severity: []string{"warning", "critical", "", "info"}[r.IntN(4)], URL: w()}
	if r.IntN(3) == 0 {
		i.Since = base - r.Int64N(5)*60000
	}
	if r.IntN(30) == 0 {
		i.Since = -1
	}
	return i
}

// randomPublished is a publisher's file: valid, mostly, its times around base.
func randomPublished(r *rand.Rand, base int64) Published {
	p := Published{Revision: base - r.Int64N(10)*60000, Current: []Issue{}}
	if r.IntN(10) == 0 {
		p.Revision = base + r.Int64N(10)*60000
	}
	seen := map[string]bool{}
	for j := 0; j < r.IntN(5); j++ {
		i := randomIssue(r, base).clean()
		if i.Since == 0 {
			i.Since = base - r.Int64N(100)*60000
		}
		if !seen[i.Key] {
			seen[i.Key] = true
			p.Current = append(p.Current, i)
		}
	}
	if r.IntN(2) == 0 {
		for j := 0; j < r.IntN(14); j++ {
			i := randomIssue(r, base).clean()
			i.Since = base - r.Int64N(100)*60000
			resolved := i.Since + r.Int64N(60)*60000
			if r.IntN(5) == 0 {
				resolved = base - 31*24*3600*1000 + r.Int64N(3)*24*3600*1000
			}
			p.Pending = append(p.Pending, Incident{"test", i, resolved})
		}
	}
	return p
}

func generatePublishCases(r *rand.Rand) []*publishCase {
	replies := publishReplies()
	base := int64(1764000000000)
	minute := int64(60000)
	var cases []*publishCase
	add := func(pc *publishCase) {
		if pc.URL == "" {
			pc.URL = "server"
		}
		if pc.Source == "" {
			pc.Source = "test"
		}
		if pc.Token == nil {
			pc.Token = fileText("private")
		}
		cases = append(cases, pc)
	}
	down := Issue{Key: "x", Title: "Down", Severity: "warning"}
	// The Go test's situation: an outage, a restart, the recovery sent before its history.
	add(&publishCase{Name: "latest state before history", Replies: []rawReply{replies[5], replies[5]},
		Steps: []publishStep{{Now: base, Issues: []Issue{down}}, {Now: base + minute, Issues: []Issue{down}}, {Now: base + 2*minute}, {Now: base + 3*minute}}})
	add(&publishCase{Name: "since kept while current", Steps: []publishStep{{Now: base, Issues: []Issue{down}}, {Now: base + minute, Issues: []Issue{down}}, {Now: base + 2*minute, Issues: []Issue{down, {Key: "y", Title: "Slow"}}}, {Now: base + 3*minute, Issues: []Issue{{Key: "y", Title: "Slow"}}}}})
	add(&publishCase{Name: "an occurrence that starts again", Steps: []publishStep{{Now: base, Issues: []Issue{{Key: "x", Title: "Down", Since: base - minute}}}, {Now: base + minute, Issues: []Issue{{Key: "x", Title: "Down", Since: base}}}}})
	add(&publishCase{Name: "a clock going back", Steps: []publishStep{{Now: base, Issues: []Issue{down}}, {Now: base - 10*minute, Issues: []Issue{down}}, {Now: base - 20*minute}}})
	add(&publishCase{Name: "expectBy", ExpectBy: base + 20*minute, Steps: []publishStep{{Now: base}}})
	add(&publishCase{Name: "expectBy negative", ExpectBy: -1, Steps: []publishStep{{Now: base}}})
	add(&publishCase{Name: "canceled", Steps: []publishStep{{Now: base, Issues: []Issue{down}, Canceled: true}, {Now: base + minute}}})
	add(&publishCase{Name: "a time before 1970", Steps: []publishStep{{Now: -5 * minute, Issues: []Issue{down}}}})
	add(&publishCase{Name: "time zero", Steps: []publishStep{{Now: 0, Issues: []Issue{down}}}})
	for _, src := range []string{"", " bad", "a\tb", strings.Repeat("s", 150), strings.Repeat("s", 151), "home-sync/nelsonpc", "é"} {
		add(&publishCase{Name: "source " + strconv.Quote(src), Source: src, Steps: []publishStep{{Now: base, Issues: []Issue{down}}}})
	}
	cases[len(cases)-7].Source = "" // add fills an empty one in; this case means it
	for _, tok := range []string{"", "   \n", "tok\r\n", "\ttok en  ", "\u0085tok　", "\xfftok"} {
		add(&publishCase{Name: "token " + strconv.Quote(tok), Token: fileText(tok), Steps: []publishStep{{Now: base, Issues: []Issue{down}}}})
	}
	add(&publishCase{Name: "no token file", Token: &fileSetup{Kind: "none"}, Steps: []publishStep{{Now: base}}})
	add(&publishCase{Name: "token is a folder", Token: &fileSetup{Kind: "dir"}, Steps: []publishStep{{Now: base}}})
	add(&publishCase{Name: "no folder", NoDir: true, Steps: []publishStep{{Now: base, Issues: []Issue{down}}, {Now: base + minute}}})
	add(&publishCase{Name: "lock is a folder", LockDir: true, Steps: []publishStep{{Now: base}}})
	add(&publishCase{Name: "file is a folder", File: &fileSetup{Kind: "dir"}, Steps: []publishStep{{Now: base}}})
	for _, text := range publishedTexts {
		add(&publishCase{Name: "file " + strconv.Quote(text), File: fileText(text), Steps: []publishStep{{Now: base, Issues: []Issue{down}}, {Now: base + minute}}})
	}
	for i, reply := range replies {
		add(&publishCase{Name: fmt.Sprint("reply ", i), Replies: []rawReply{reply}, File: fileText(fmt.Sprintf(`{"revision":1,"current":[{"key":"gone","title":"Down","severity":"warning","since":%d}]}`, base-minute)),
			Steps: []publishStep{{Now: base, Issues: []Issue{down}}, {Now: base + minute, Issues: []Issue{down}}}})
	}
	add(&publishCase{Name: "unreachable", URL: "unreachable", Steps: []publishStep{{Now: base, Issues: []Issue{down}}}})
	add(&publishCase{Name: "bad URL", URL: "bad", Steps: []publishStep{{Now: base, Issues: []Issue{down}}}})
	add(&publishCase{Name: "trailing slashes", URL: "server//", Steps: []publishStep{{Now: base, Issues: []Issue{down}}}})
	// Invalid conditions: refused before the file is touched.
	add(&publishCase{Name: "no key", Steps: []publishStep{{Now: base, Issues: []Issue{{Title: "Down"}}}}})
	add(&publishCase{Name: "no title", Steps: []publishStep{{Now: base, Issues: []Issue{{Key: "k"}}}}})
	add(&publishCase{Name: "duplicate key", Steps: []publishStep{{Now: base, Issues: []Issue{down, down}}}})
	add(&publishCase{Name: "duplicate once cleaned", Steps: []publishStep{{Now: base, Issues: []Issue{{Key: "a b", Title: "t"}, {Key: " a\tb", Title: "t"}}}}})
	add(&publishCase{Name: "info severity", Steps: []publishStep{{Now: base, Issues: []Issue{{Key: "k", Title: "t", Severity: "info"}}}}})
	add(&publishCase{Name: "since before", Steps: []publishStep{{Now: base, Issues: []Issue{{Key: "k", Title: "t", Since: -5}}}}})
	many := make([]Issue, 1025)
	for i := range many {
		many[i] = Issue{Key: fmt.Sprint("k", i), Title: "t"}
	}
	add(&publishCase{Name: "1024 conditions", Steps: []publishStep{{Now: base, Issues: many[:1024]}, {Now: base + minute}}})
	add(&publishCase{Name: "1025 conditions", Steps: []publishStep{{Now: base, Issues: many}}})
	huge := Issue{Key: "k", Title: "t", Detail: strings.Repeat("d", MaxMessage)}
	add(&publishCase{Name: "a snapshot too large", Steps: []publishStep{{Now: base, Issues: []Issue{huge}}}})
	hugeOld, _ := json.Marshal(Published{Revision: 1, Current: []Issue{{Key: "k", Title: "t", Severity: "warning", Since: base - minute, Detail: strings.Repeat("d", MaxMessage)}}})
	add(&publishCase{Name: "a resolved one too large", File: fileText(string(hugeOld)), Steps: []publishStep{{Now: base}, {Now: base + minute}}})
	// Pending past one run's 10, and past MaxHistory.
	for _, n := range []int{9, 10, 11, 25, MaxHistory + 50} {
		p := Published{Revision: base - minute, Current: []Issue{}}
		for i := 0; i < n; i++ {
			p.Pending = append(p.Pending, Incident{"test", Issue{Key: fmt.Sprint("p", i), Title: "Down", Severity: "warning", Since: base - 100*minute}, base - 50*minute + int64(i)})
		}
		b, _ := json.Marshal(p)
		add(&publishCase{Name: fmt.Sprint(n, " pending"), File: fileText(string(b)), Steps: []publishStep{{Now: base, Issues: []Issue{down}}, {Now: base + minute}, {Now: base + 2*minute}}})
	}
	add(&publishCase{Name: "pending kept 30 days", File: fileText(fmt.Sprintf(`{"revision":1,"current":[],"pending":[%s]}`, strings.Join([]string{
		fmt.Sprintf(`{"source":"test","issue":{"key":"in","title":"t","severity":"warning","since":1},"resolved":%d}`, base-30*24*3600*1000),
		fmt.Sprintf(`{"source":"test","issue":{"key":"out","title":"t","severity":"warning","since":1},"resolved":%d}`, base-30*24*3600*1000-1),
		fmt.Sprintf(`{"source":"other","issue":{"key":"other","title":"t","severity":"warning","since":1},"resolved":%d}`, base),
	}, ","))), Replies: []rawReply{replies[0], replies[5]}, Steps: []publishStep{{Now: base}, {Now: base + minute}}})

	// Generated ones.
	for i := 0; i < 800; i++ {
		pc := &publishCase{Name: fmt.Sprint("generated ", i)}
		now := base + r.Int64N(10)*minute
		switch k := r.IntN(10); {
		case k < 4:
		case k < 8:
			b, _ := json.Marshal(randomPublished(r, now))
			pc.File = fileText(string(b))
		default:
			pc.File = fileText(publishedTexts[r.IntN(len(publishedTexts))])
		}
		if r.IntN(10) == 0 {
			pc.URL = []string{"server//", "unreachable", "bad"}[r.IntN(3)]
		}
		if r.IntN(5) == 0 {
			pc.ExpectBy = now + r.Int64N(60)*minute
		}
		for j := 0; j < r.IntN(10); j++ {
			pc.Replies = append(pc.Replies, replies[r.IntN(len(replies)-1)])
		}
		for j := 0; j < 1+r.IntN(5); j++ {
			now += r.Int64N(30) * minute
			if r.IntN(10) == 0 {
				now += 31 * 24 * 3600 * 1000
			}
			if r.IntN(15) == 0 {
				now -= r.Int64N(30) * minute
			}
			st := publishStep{Now: now, Canceled: r.IntN(25) == 0}
			// Most steps' conditions are ones Decode takes, so the sends are reached; the
			// rest are as random as they come.
			valid := r.IntN(5) != 0
			keys := map[string]bool{}
			for k := 0; k < r.IntN(5); k++ {
				i := randomIssue(r, now)
				if valid {
					c := i.clean()
					if c.Key == "" || keys[c.Key] {
						i.Key = fmt.Sprint("k", k)
					}
					if c.Title == "" {
						i.Title = "Down"
					}
					if c.Severity != "warning" && c.Severity != "critical" {
						i.Severity = "critical"
					}
					if i.Since < 0 {
						i.Since = 0
					}
					keys[i.clean().Key] = true
				}
				st.Issues = append(st.Issues, i)
			}
			pc.Steps = append(pc.Steps, st)
		}
		add(pc)
	}
	return cases
}

// TestComparePublish writes the publisher's cases and the Go's results into
// $CMP_DIR/go-publish.json. Without CMP_DIR it does nothing.
func TestComparePublish(t *testing.T) {
	dir := os.Getenv("CMP_DIR")
	if dir == "" {
		t.Skip("CMP_DIR not set")
	}
	cases := generatePublishCases(rand.New(rand.NewPCG(91, 2)))
	steps := 0
	for _, pc := range cases {
		runPublishCase(t, pc)
		steps += len(pc.Steps)
	}
	b, _ := json.Marshal(cases)
	if err := os.WriteFile(filepath.Join(dir, "go-publish.json"), b, 0o644); err != nil {
		t.Fatal(err)
	}
	t.Logf("%d publisher cases, %d steps", len(cases), steps)
}

type fileCase struct {
	Op   string     `json:"op"` // read or read_catalog
	Name string     `json:"name"`
	File *fileSetup `json:"file"`
	// Where the file is: "" its folder, "no_dir" a folder that isn't there, "file_dir" a
	// folder that is a file.
	Where string `json:"where,omitempty"`
	Now   int64  `json:"now"`
	Out   string `json:"out"`
}

// randomState is a listener's state as the listener makes it: a new one, then messages.
func randomState(r *rand.Rand, base int64) *State {
	s := New(time.UnixMilli(base - r.Int64N(100)*60000))
	for k := 0; k < r.IntN(6); k++ {
		var ms []Message
		for j := 0; j < 1+r.IntN(4); j++ {
			now := base - r.Int64N(60)*60000
			m := Message{Schema: Schema, Kind: "snapshot", Source: []string{"test", "homesvc/nas", "home-sync/nelsonpc", "lights/hubitat"}[r.IntN(4)], Revision: now, Observed: now, Issues: []Issue{}}
			if r.IntN(4) == 0 {
				i := randomIssue(r, now)
				i.Since = now - r.Int64N(40)*24*3600*1000
				m.Kind, m.Issues = "resolved", nil
				m.Incident = &Incident{m.Source, i, now}
			} else {
				for k := 0; k < r.IntN(4); k++ {
					i := randomIssue(r, now)
					if i.Since == 0 {
						i.Since = now
					}
					m.Issues = append(m.Issues, i)
				}
			}
			b, _ := json.Marshal(m)
			if m, err := Decode(b); err == nil {
				ms = append(ms, m)
			}
		}
		s.ApplyBatch(ms, fmt.Sprint(k), time.UnixMilli(base))
	}
	if r.IntN(3) == 0 {
		s.Local = map[string]Issue{"source/test": {Key: "source/test", Title: "t", Severity: "warning", Since: base}}
	}
	if r.IntN(4) == 0 {
		s.Problems = map[string]string{"a": "b"}
	}
	return s
}

// corrupt breaks at most one saved source and one saved incident, so the error names
// the same one whichever order Go's map gives.
func corrupt(r *rand.Rand, b []byte) []byte {
	var raw map[string]json.RawMessage
	if json.Unmarshal(b, &raw) != nil {
		return b
	}
	switch r.IntN(12) {
	case 0:
		raw["version"] = json.RawMessage("2")
	case 1:
		delete(raw, "cursor")
	case 2:
		raw["cursor"] = json.RawMessage(`""`)
	case 3:
		raw["sources"] = json.RawMessage("null")
	case 4:
		delete(raw, "history")
	case 5:
		raw["local"] = json.RawMessage("null")
	case 6:
		var sources map[string]json.RawMessage
		json.Unmarshal(raw["sources"], &sources)
		sources[[]string{"bad source", "", "x"}[r.IntN(3)]] = json.RawMessage(`{"revision":1,"observed":1,"issues":[]}`)
		raw["sources"], _ = json.Marshal(sources)
	case 7:
		var sources map[string]json.RawMessage
		json.Unmarshal(raw["sources"], &sources)
		sources["test"] = json.RawMessage([]string{`{"revision":0,"observed":1,"issues":[]}`, `{"revision":1,"observed":1}`, `{"revision":1,"observed":1,"issues":[{"key":"k"}]}`, `{"revision":1,"observed":1,"issues":"x"}`}[r.IntN(4)])
		raw["sources"], _ = json.Marshal(sources)
	case 8:
		var history map[string]json.RawMessage
		json.Unmarshal(raw["history"], &history)
		history["0123456789abcdef0123456789abcdef"] = json.RawMessage(`{"source":"test","issue":{"key":"k","title":"t","severity":"warning","since":1},"resolved":1764000000000}`)
		raw["history"], _ = json.Marshal(history)
	case 9:
		var history map[string]json.RawMessage
		json.Unmarshal(raw["history"], &history)
		i := Incident{"test", Issue{Key: "k", Title: "t", Severity: "info", Since: 1}, 1764000000000}
		hb, _ := json.Marshal(i)
		history[i.ID()] = hb
		raw["history"], _ = json.Marshal(history)
	case 10:
		raw["attention"] = json.RawMessage("-1")
	default:
		return b[:r.IntN(len(b))]
	}
	out, _ := json.Marshal(raw)
	return out
}

var stateTexts = []string{"", "null", "{}", "[]", "garbage", " ", "\xef\xbb\xbf{}",
	`{"version":1,"created":1,"cursor":"all","sources":{},"history":{},"local":{}}`,
	`{"version":1,"created":1,"cursor":"all","sources":{},"history":{},"local":{},"problems":{},"attention":18446744073709551615}`,
	`{"version":1,"created":1,"cursor":"all","sources":{},"history":{},"local":{},"attention":18446744073709551616}`,
	`{"Version":1,"CREATED":1,"Cursor":"x","SOURCES":{},"History":{},"local":{}}`,
	`{"version":1.0,"created":1,"cursor":"all","sources":{},"history":{},"local":{}}`,
	`{"version":1,"cursor":"all","sources":{"s":{"revision":1,"observed":1,"issues":[]}},"history":{},"local":{},"sources":{}}`,
}

func generateFileCases(r *rand.Rand) []*fileCase {
	base := int64(1764000000000)
	var cases []*fileCase
	for _, text := range stateTexts {
		cases = append(cases, &fileCase{Op: "read", Name: "text", File: fileText(text), Now: base})
	}
	cases = append(cases,
		&fileCase{Op: "read", Name: "missing", File: &fileSetup{Kind: "none"}, Now: base},
		&fileCase{Op: "read", Name: "no folder", File: &fileSetup{Kind: "none"}, Where: "no_dir", Now: base},
		&fileCase{Op: "read", Name: "folder is a file", File: &fileSetup{Kind: "none"}, Where: "file_dir", Now: base},
		&fileCase{Op: "read", Name: "a folder", File: &fileSetup{Kind: "dir"}, Now: base},
	)
	for i := 0; i < 1500; i++ {
		s := randomState(r, base)
		b, _ := json.Marshal(s)
		if r.IntN(2) == 0 {
			b = corrupt(r, b)
		}
		now := base + r.Int64N(40)*24*3600*1000
		cases = append(cases, &fileCase{Op: "read", Name: fmt.Sprint("generated ", i), File: fileText(string(b)), Now: now})
	}
	// Past MaxHistory, so trim keeps the newest.
	{
		s := New(time.UnixMilli(base))
		for i := 0; i < MaxHistory+30; i++ {
			h := Incident{"test", Issue{Key: fmt.Sprint("k", i), Title: "Down", Severity: "warning", Since: base}, base + int64(i%7)*1000}
			s.History[h.ID()] = h
		}
		b, _ := json.Marshal(s)
		cases = append(cases, &fileCase{Op: "read", Name: "past MaxHistory", File: fileText(string(b)), Now: base + 24*3600*1000})
	}
	catalogs := []string{`{}`, `{"sources":[]}`, `{"sources":[{"id":"a","name":"A"}]}`, `{"sources":[{"id":"a","name":"A"},{"id":"a","name":"B"}]}`, `{"sources":[{"id":"a","name":"A","max_age_seconds":-1}]}`, `[`, ``, `null`}
	for _, c := range catalogs {
		cases = append(cases, &fileCase{Op: "read_catalog", Name: "text", File: fileText(c)})
	}
	cases = append(cases,
		&fileCase{Op: "read_catalog", Name: "missing", File: &fileSetup{Kind: "none"}},
		&fileCase{Op: "read_catalog", Name: "a folder", File: &fileSetup{Kind: "dir"}},
		&fileCase{Op: "read_catalog", Name: "no folder", File: &fileSetup{Kind: "none"}, Where: "no_dir"},
	)
	return cases
}

func runFileCase(t *testing.T, fc *fileCase) {
	root := t.TempDir()
	dir := filepath.Join(root, "state")
	switch fc.Where {
	case "no_dir":
	case "file_dir":
		os.WriteFile(dir, []byte("x"), 0o600)
	default:
		os.Mkdir(dir, 0o755)
	}
	path := filepath.Join(dir, "current.json")
	if fc.Where == "" {
		if err := setUp(path, fc.File); err != nil {
			t.Fatal(err)
		}
	}
	var v any
	var err error
	if fc.Op == "read" {
		v, err = Read(path, time.UnixMilli(fc.Now))
	} else {
		v, err = ReadCatalog(path)
	}
	if err != nil {
		fc.Out = "error: " + normalize(err.Error(), root, "")
		return
	}
	b, _ := json.Marshal(v)
	if len(b) > 64*1024 {
		h := sha256.Sum256(b)
		fc.Out = "sha256:" + hex.EncodeToString(h[:])
		return
	}
	fc.Out = string(b)
}

// TestCompareFiles writes Read's and ReadCatalog's cases and the Go's answers into
// $CMP_DIR/go-files.json. Without CMP_DIR it does nothing.
func TestCompareFiles(t *testing.T) {
	dir := os.Getenv("CMP_DIR")
	if dir == "" {
		t.Skip("CMP_DIR not set")
	}
	cases := generateFileCases(rand.New(rand.NewPCG(91, 3)))
	for _, fc := range cases {
		runFileCase(t, fc)
	}
	b, _ := json.Marshal(cases)
	if err := os.WriteFile(filepath.Join(dir, "go-files.json"), b, 0o644); err != nil {
		t.Fatal(err)
	}
	t.Logf("%d file cases", len(cases))
}

// TestStopPeer is the Go half of the stop event's comparison, run by the Rust test
// (compare_publish.rs) as a child: with CMP_STOP_PEER "listen:<socket>" it makes the
// listener's stop event, says "ready" and waits until the Rust side sets it; with
// "request:<socket>" it asks the Rust side's listener to stop and prints the answer.
func TestStopPeer(t *testing.T) {
	peer := os.Getenv("CMP_STOP_PEER")
	if peer == "" {
		t.Skip("CMP_STOP_PEER not set")
	}
	op, socket, _ := strings.Cut(peer, ":")
	switch op {
	case "listen":
		ctx, err := StopRequested(socket)
		if err != nil {
			fmt.Println("error:", err)
			return
		}
		fmt.Println("ready")
		select {
		case <-ctx.Done():
			fmt.Println("stopped")
		case <-time.After(time.Minute):
			fmt.Println("not stopped")
		}
	case "request":
		ok, err := RequestStop(socket)
		fmt.Println("answer:", ok, err)
	}
}
