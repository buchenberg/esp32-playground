// esp32mcp exposes an ESP32 running the "agent hands" firmware as MCP tools.
//
// It is a stdio MCP server: newline-delimited JSON-RPC 2.0 in and out, stdlib
// only. Point yaah at it with:
//
//	mcp_servers:
//	  esp32:
//	    command: /Users/greg/Code/esp32/agenthands/mcp/esp32mcp
//
// The board is reached over HTTP. IPv4 is forced on the dialer: the board's
// mDNS record also carries a link-local IPv6 address, and Go's default dialer
// prefers it, which fails to connect even though IPv4 works.
package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"strings"
	"time"
)

const (
	defaultBaseURL  = "http://yaah-esp32.local"
	protocolVersion = "2024-11-05"
	requestTimeout  = 20 * time.Second
)

type rpcRequest struct {
	JSONRPC string          `json:"jsonrpc"`
	ID      json.RawMessage `json:"id,omitempty"`
	Method  string          `json:"method"`
	Params  json.RawMessage `json:"params,omitempty"`
}

type rpcError struct {
	Code    int    `json:"code"`
	Message string `json:"message"`
}

type rpcResponse struct {
	JSONRPC string          `json:"jsonrpc"`
	ID      json.RawMessage `json:"id,omitempty"`
	Result  any             `json:"result,omitempty"`
	Error   *rpcError       `json:"error,omitempty"`
}

type toolContent struct {
	Type string `json:"type"`
	Text string `json:"text"`
}

type toolResult struct {
	Content []toolContent `json:"content"`
	IsError bool          `json:"isError,omitempty"`
}

type tool struct {
	Name        string          `json:"name"`
	Description string          `json:"description"`
	InputSchema json.RawMessage `json:"inputSchema"`
}

type callParams struct {
	Name      string          `json:"name"`
	Arguments json.RawMessage `json:"arguments,omitempty"`
}

func main() {
	baseURL := os.Getenv("ESP32_BASE_URL")
	if baseURL == "" {
		baseURL = defaultBaseURL
	}
	baseURL = strings.TrimSuffix(baseURL, "/")

	// ESP32MCP_DEBUG=1 traces the protocol on stderr. stdout stays pure
	// JSON-RPC, so this is safe to leave enabled while debugging a client.
	debug := os.Getenv("ESP32MCP_DEBUG") == "1"
	logf := func(format string, args ...any) {
		if debug {
			fmt.Fprintf(os.Stderr, "esp32mcp: "+format+"\n", args...)
		}
	}
	logf("start base=%s", baseURL)

	s := &server{
		baseURL: baseURL,
		client:  newHTTPClient(),
	}

	// stdout carries the protocol and nothing else; diagnostics go to stderr.
	enc := json.NewEncoder(os.Stdout)
	in := bufio.NewScanner(os.Stdin)
	in.Buffer(make([]byte, 0, 64*1024), 4*1024*1024)

	for in.Scan() {
		line := bytes.TrimSpace(in.Bytes())
		if len(line) == 0 {
			continue
		}

		var req rpcRequest
		if err := json.Unmarshal(line, &req); err != nil {
			fmt.Fprintf(os.Stderr, "esp32mcp: bad json: %v\n", err)
			continue
		}
		logf("-> %s id=%s", req.Method, string(req.ID))

		// Notifications (no id) get no reply: e.g. notifications/initialized.
		if len(req.ID) == 0 {
			continue
		}

		resp := rpcResponse{JSONRPC: "2.0", ID: req.ID}
		result, rerr := s.dispatch(req)
		if rerr != nil {
			resp.Error = rerr
		} else {
			resp.Result = result
		}
		if rerr != nil {
			logf("<- %s error: %s", req.Method, rerr.Message)
		} else {
			logf("<- %s ok", req.Method)
		}
		if err := enc.Encode(resp); err != nil {
			fmt.Fprintf(os.Stderr, "esp32mcp: write: %v\n", err)
			return
		}
	}
	if err := in.Err(); err != nil {
		fmt.Fprintf(os.Stderr, "esp32mcp: read: %v\n", err)
	}
}

func newHTTPClient() *http.Client {
	dialer := &net.Dialer{Timeout: 5 * time.Second}
	return &http.Client{
		Timeout: requestTimeout,
		Transport: &http.Transport{
			// "tcp4" is the whole point: skip the link-local IPv6 record.
			DialContext: func(ctx context.Context, _, addr string) (net.Conn, error) {
				return dialer.DialContext(ctx, "tcp4", addr)
			},
			DisableKeepAlives: true,
		},
	}
}

type server struct {
	baseURL string
	client  *http.Client
}

func (s *server) dispatch(req rpcRequest) (any, *rpcError) {
	switch req.Method {
	case "initialize":
		return map[string]any{
			"protocolVersion": protocolVersion,
			"capabilities":    map[string]any{"tools": map[string]any{}},
			"serverInfo": map[string]any{
				"name":    "esp32-hands",
				"version": "0.1.0",
			},
		}, nil
	case "ping":
		return map[string]any{}, nil
	case "tools/list":
		return map[string]any{"tools": toolList()}, nil
	case "tools/call":
		return s.callTool(req.Params)
	default:
		return nil, &rpcError{Code: -32601, Message: "method not found: " + req.Method}
	}
}

func toolList() []tool {
	return []tool{
		{
			Name:        "esp32_status",
			Description: "Read live telemetry from the ESP32: chip model, heap, uptime, WiFi RSSI, running OTA slot, and how many blink pulses it has executed.",
			InputSchema: json.RawMessage(`{"type":"object","properties":{},"additionalProperties":false}`),
		},
		{
			Name:        "esp32_blink",
			Description: "Pulse a GPIO pin on the ESP32 a number of times. Blocks on the board until the pulses finish, so the reply means the hardware actually moved. Returns the cumulative pulse counter.",
			InputSchema: json.RawMessage(`{"type":"object","properties":{"count":{"type":"integer","minimum":1,"maximum":20,"description":"pulses, default 3"},"ms":{"type":"integer","minimum":20,"maximum":1000,"description":"half-period per pulse in ms, default 120"},"pin":{"type":"integer","description":"GPIO number; defaults to the board LED pin (2)"}},"additionalProperties":false}`),
		},
		{
			Name:        "esp32_gpio_set",
			Description: "Drive one allowlisted GPIO pin high or low and leave it there. The board refuses strapping pins, the SPI flash pins (6-11), and input-only pins (34-39).",
			InputSchema: json.RawMessage(`{"type":"object","properties":{"pin":{"type":"integer","description":"GPIO number"},"value":{"type":"integer","enum":[0,1],"description":"1 = high, 0 = low"}},"required":["pin","value"],"additionalProperties":false}`),
		},
		{
			Name:        "esp32_wifi_scan",
			Description: "Scan for nearby WiFi networks from the board's radio, returning SSID, signal strength, and channel for each.",
			InputSchema: json.RawMessage(`{"type":"object","properties":{},"additionalProperties":false}`),
		},
		{
			Name:        "esp32_ui_state",
			Description: "Read the board's virtual UI: 8 virtual LEDs, a 0-100 gauge, a text label, and the physical pin levels written so far. This is what the browser page at the board's IP renders.",
			InputSchema: json.RawMessage(`{"type":"object","properties":{},"additionalProperties":false}`),
		},
		{
			Name:        "esp32_ui_led",
			Description: "Set one of the 8 virtual LEDs on the board's web UI. Use this to show visible state in the browser when no physical LED is wired.",
			InputSchema: json.RawMessage(`{"type":"object","properties":{"id":{"type":"integer","minimum":0,"maximum":7,"description":"LED index 0-7"},"value":{"type":"string","enum":["1","0","toggle"],"description":"1 = on, 0 = off, toggle = flip (default toggle)"}},"required":["id"],"additionalProperties":false}`),
		},
		{
			Name:        "esp32_ui_gauge",
			Description: "Set the 0-100 gauge on the board's web UI, for showing a level or percentage.",
			InputSchema: json.RawMessage(`{"type":"object","properties":{"value":{"type":"integer","minimum":0,"maximum":100}},"required":["value"],"additionalProperties":false}`),
		},
		{
			Name:        "esp32_ui_label",
			Description: "Set the text label on the board's web UI (max 120 chars), e.g. the current task or a status word.",
			InputSchema: json.RawMessage(`{"type":"object","properties":{"text":{"type":"string","description":"text to display"}},"required":["text"],"additionalProperties":false}`),
		},
		{
			Name:        "esp32_lnn_state",
			Description: "Read both liquid networks on the board. \"hp\" is the hand-picked 8-neuron network (nothing learned); \"tr\" is the trained one, whose \"prob\" array is a 4-way softmax over log-spaced input-frequency bands (0.30-0.53, 0.53-0.95, 0.95-1.69, 1.69-3.00 Hz) and \"cls\" the winning band. Each neuron reports its base time constant tau, the tau in force this tick (tauEff), what is pulling it (act) and how far it moved (delta). Use it to answer \"what does the network say about this signal\".",
			InputSchema: json.RawMessage(`{"type":"object","properties":{},"additionalProperties":false}`),
		},
		{
			Name:        "esp32_lnn_stimulus",
			Description: "Drive the liquid networks. mode=auto hands the input to the board's own 0.15 Hz oscillator; mode=manual holds a level (0-100, where 50 is zero and the ends are +/-1); mode=sine with hz sweeps a continuous tone, which is what the trained classifier was trained on. Raising the input shortens every neuron's time constant -- the adaptive behaviour worth watching.",
			InputSchema: json.RawMessage(`{"type":"object","properties":{"value":{"type":"integer","minimum":0,"maximum":100,"description":"manual stimulus level; 50 is zero"},"mode":{"type":"string","enum":["auto","manual","sine"],"description":"auto = board oscillator, manual = hold the last value, sine = continuous tone at hz"},"hz":{"type":"number","description":"sine frequency in Hz (0.3-3.0 is the range the classifier was trained on); implies mode=sine"}},"additionalProperties":false}`),
		},
	}
}

func (s *server) callTool(raw json.RawMessage) (any, *rpcError) {
	var p callParams
	if err := json.Unmarshal(raw, &p); err != nil {
		return nil, &rpcError{Code: -32602, Message: "invalid params: " + err.Error()}
	}

	var (
		path string
		err  *rpcError
	)

	switch p.Name {
	case "esp32_status":
		path = "/status"
	case "esp32_blink":
		path, err = s.blinkPath(p.Arguments)
	case "esp32_gpio_set":
		path, err = s.gpioPath(p.Arguments)
	case "esp32_wifi_scan":
		path = "/scan"
	case "esp32_ui_state":
		path = "/ui/state"
	case "esp32_ui_led":
		path, err = s.uiLedPath(p.Arguments)
	case "esp32_ui_gauge":
		path, err = s.uiGaugePath(p.Arguments)
	case "esp32_ui_label":
		path, err = s.uiLabelPath(p.Arguments)
	case "esp32_lnn_state":
		path = "/lnn"
	case "esp32_lnn_stimulus":
		path, err = stimulusPath(p.Arguments)
	default:
		return nil, &rpcError{Code: -32601, Message: "unknown tool: " + p.Name}
	}
	if err != nil {
		return toolResult{Content: []toolContent{{Type: "text", Text: err.Message}}, IsError: true}, nil
	}

	body, herr := s.get(path)
	if herr != nil {
		return toolResult{
			Content: []toolContent{{Type: "text", Text: fmt.Sprintf("esp32 %s failed: %v", s.baseURL+path, herr)}},
			IsError: true,
		}, nil
	}
	return toolResult{Content: []toolContent{{Type: "text", Text: body}}}, nil
}

func (s *server) blinkPath(raw json.RawMessage) (string, *rpcError) {
	var args struct {
		Count *int `json:"count"`
		MS    *int `json:"ms"`
		Pin   *int `json:"pin"`
	}
	if len(raw) > 0 {
		if err := json.Unmarshal(raw, &args); err != nil {
			return "", &rpcError{Code: -32602, Message: "invalid arguments: " + err.Error()}
		}
	}
	path := "/blink"
	if args.Count != nil {
		path += fmt.Sprintf("?count=%d", *args.Count)
	}
	if args.MS != nil {
		sep := "?"
		if strings.Contains(path, "?") {
			sep = "&"
		}
		path += sep + fmt.Sprintf("ms=%d", *args.MS)
	}
	if args.Pin != nil {
		sep := "?"
		if strings.Contains(path, "?") {
			sep = "&"
		}
		path += sep + fmt.Sprintf("pin=%d", *args.Pin)
	}
	return path, nil
}

func (s *server) gpioPath(raw json.RawMessage) (string, *rpcError) {
	var args struct {
		Pin   *int `json:"pin"`
		Value *int `json:"value"`
	}
	if len(raw) > 0 {
		if err := json.Unmarshal(raw, &args); err != nil {
			return "", &rpcError{Code: -32602, Message: "invalid arguments: " + err.Error()}
		}
	}
	if args.Pin == nil || args.Value == nil {
		return "", &rpcError{Code: -32602, Message: "pin and value are required"}
	}
	if *args.Value != 0 && *args.Value != 1 {
		return "", &rpcError{Code: -32602, Message: "value must be 0 or 1"}
	}
	return fmt.Sprintf("/gpio?pin=%d&value=%d", *args.Pin, *args.Value), nil
}

func (s *server) uiLedPath(raw json.RawMessage) (string, *rpcError) {
	var args struct {
		ID    *int   `json:"id"`
		Value string `json:"value"`
	}
	if len(raw) > 0 {
		if err := json.Unmarshal(raw, &args); err != nil {
			return "", &rpcError{Code: -32602, Message: "invalid arguments: " + err.Error()}
		}
	}
	if args.ID == nil {
		return "", &rpcError{Code: -32602, Message: "id is required"}
	}
	if *args.ID < 0 || *args.ID > 7 {
		return "", &rpcError{Code: -32602, Message: "id must be 0..7"}
	}
	value := args.Value
	if value == "" {
		value = "toggle"
	}
	if value != "1" && value != "0" && value != "toggle" {
		return "", &rpcError{Code: -32602, Message: "value must be 1, 0, or toggle"}
	}
	return fmt.Sprintf("/ui/led?id=%d&value=%s", *args.ID, value), nil
}

func (s *server) uiGaugePath(raw json.RawMessage) (string, *rpcError) {
	var args struct {
		Value *int `json:"value"`
	}
	if len(raw) > 0 {
		if err := json.Unmarshal(raw, &args); err != nil {
			return "", &rpcError{Code: -32602, Message: "invalid arguments: " + err.Error()}
		}
	}
	if args.Value == nil {
		return "", &rpcError{Code: -32602, Message: "value is required"}
	}
	if *args.Value < 0 || *args.Value > 100 {
		return "", &rpcError{Code: -32602, Message: "value must be 0..100"}
	}
	return fmt.Sprintf("/ui/gauge?value=%d", *args.Value), nil
}

func (s *server) uiLabelPath(raw json.RawMessage) (string, *rpcError) {
	var args struct {
		Text *string `json:"text"`
	}
	if len(raw) > 0 {
		if err := json.Unmarshal(raw, &args); err != nil {
			return "", &rpcError{Code: -32602, Message: "invalid arguments: " + err.Error()}
		}
	}
	if args.Text == nil {
		return "", &rpcError{Code: -32602, Message: "text is required"}
	}
	return "/ui/label?text=" + url.QueryEscape(*args.Text), nil
}

func stimulusPath(raw json.RawMessage) (string, *rpcError) {
	var args struct {
		Value *int     `json:"value"`
		Mode  string   `json:"mode"`
		Hz    *float64 `json:"hz"`
	}
	if len(raw) > 0 {
		if err := json.Unmarshal(raw, &args); err != nil {
			return "", &rpcError{Code: -32602, Message: "invalid arguments: " + err.Error()}
		}
	}
	switch args.Mode {
	case "", "auto", "manual", "sine":
	default:
		return "", &rpcError{Code: -32602, Message: `mode must be "auto", "manual" or "sine"`}
	}
	if args.Hz != nil && args.Mode != "" && args.Mode != "sine" {
		return "", &rpcError{Code: -32602, Message: "hz only applies to mode=sine"}
	}
	// A held level and a swept tone are different drivers; sending both used to
	// silently give the caller manual mode, which is the sort of quiet
	// surprise a tool call should refuse instead.
	if args.Value != nil && (args.Hz != nil || args.Mode == "sine") {
		return "", &rpcError{Code: -32602, Message: "value cannot be combined with hz or mode=sine"}
	}
	if args.Value == nil && args.Mode == "" && args.Hz == nil {
		return "", &rpcError{Code: -32602, Message: "one of value, mode or hz is required"}
	}

	var parts []string
	if args.Value != nil {
		if *args.Value < 0 || *args.Value > 100 {
			return "", &rpcError{Code: -32602, Message: "value must be 0..100"}
		}
		parts = append(parts, fmt.Sprintf("value=%d", *args.Value))
	}
	// hz implies mode=sine on the board, so send the mode explicitly and let
	// the board's own validation be the single source of truth for the range.
	if args.Hz != nil {
		if *args.Hz <= 0 || *args.Hz > 10 {
			return "", &rpcError{Code: -32602, Message: "hz must be > 0 and <= 10"}
		}
		parts = append(parts, "mode=sine", fmt.Sprintf("hz=%g", *args.Hz))
	} else if args.Mode != "" {
		parts = append(parts, "mode="+args.Mode)
	}
	return "/ui/stimulus?" + strings.Join(parts, "&"), nil
}

func (s *server) get(path string) (string, error) {
	resp, err := s.client.Get(s.baseURL + path)
	if err != nil {
		return "", err
	}
	defer func() { _ = resp.Body.Close() }()

	body, err := io.ReadAll(io.LimitReader(resp.Body, 64*1024))
	if err != nil {
		return "", err
	}
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("status %d: %s", resp.StatusCode, strings.TrimSpace(string(body)))
	}
	return strings.TrimSpace(string(body)), nil
}
