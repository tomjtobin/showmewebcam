package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	_ "image/png"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
)

func resizeCover(src image.Image, dstW, dstH int) *image.RGBA {
	sb := src.Bounds()
	srcW := sb.Dx()
	srcH := sb.Dy()

	dstAR := float64(dstW) / float64(dstH)
	srcAR := float64(srcW) / float64(srcH)

	cropX, cropY := 0.0, 0.0
	cropW, cropH := float64(srcW), float64(srcH)
	if srcAR > dstAR {
		cropW = float64(srcH) * dstAR
		cropX = (float64(srcW) - cropW) * 0.5
	} else if srcAR < dstAR {
		cropH = float64(srcW) / dstAR
		cropY = (float64(srcH) - cropH) * 0.5
	}

	dst := image.NewRGBA(image.Rect(0, 0, dstW, dstH))
	for dy := 0; dy < dstH; dy++ {
		sy := cropY + (float64(dy)+0.5)*cropH/float64(dstH) - 0.5
		if sy < 0 {
			sy = 0
		}
		y0 := int(sy)
		y1 := y0 + 1
		if y0 >= srcH {
			y0 = srcH - 1
		}
		if y1 >= srcH {
			y1 = srcH - 1
		}
		fy := sy - float64(y0)

		for dx := 0; dx < dstW; dx++ {
			sx := cropX + (float64(dx)+0.5)*cropW/float64(dstW) - 0.5
			if sx < 0 {
				sx = 0
			}
			x0 := int(sx)
			x1 := x0 + 1
			if x0 >= srcW {
				x0 = srcW - 1
			}
			if x1 >= srcW {
				x1 = srcW - 1
			}
			fx := sx - float64(x0)

			r00, g00, b00, _ := src.At(sb.Min.X+x0, sb.Min.Y+y0).RGBA()
			r10, g10, b10, _ := src.At(sb.Min.X+x1, sb.Min.Y+y0).RGBA()
			r01, g01, b01, _ := src.At(sb.Min.X+x0, sb.Min.Y+y1).RGBA()
			r11, g11, b11, _ := src.At(sb.Min.X+x1, sb.Min.Y+y1).RGBA()

			lerp := func(c00, c10, c01, c11 uint32) uint8 {
				v := (1-fy)*((1-fx)*float64(c00)+fx*float64(c10)) +
					fy*((1-fx)*float64(c01)+fx*float64(c11))
				u := int(v/257.0 + 0.5)
				if u < 0 {
					return 0
				}
				if u > 255 {
					return 255
				}
				return uint8(u)
			}

			dst.SetRGBA(dx, dy, color.RGBA{
				R: lerp(r00, r10, r01, r11),
				G: lerp(g00, g10, g01, g11),
				B: lerp(b00, b10, b01, b11),
				A: 255,
			})
		}
	}
	return dst
}

func prepareJPEG(inPath string, width, height, quality int, raw bool) ([]byte, error) {
	if raw {
		return os.ReadFile(inPath)
	}
	f, err := os.Open(inPath)
	if err != nil {
		return nil, err
	}
	defer f.Close()

	img, format, err := image.Decode(f)
	if err != nil {
		return nil, fmt.Errorf("decode %s: %w", inPath, err)
	}
	fmt.Printf("Decoded %s (%s, %dx%d) -> %dx%d JPEG (q=%d)\n",
		inPath, format, img.Bounds().Dx(), img.Bounds().Dy(), width, height, quality)

	resized := resizeCover(img, width, height)
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, resized, &jpeg.Options{Quality: quality}); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

type serialConn struct {
	fd int
}

func openSerial(port string) (*serialConn, error) {
	fd, err := syscall.Open(port, syscall.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0)
	if err != nil {
		return nil, fmt.Errorf("open %s: %w", port, err)
	}
	// Configure raw 115200 8N1 via stty (portable across macOS/Linux without cgo)
	stty := exec.Command("stty", "-f", port, "115200", "cs8", "-cstopb", "-parenb", "raw", "-echo")
	if out, err := stty.CombinedOutput(); err != nil {
		syscall.Close(fd)
		return nil, fmt.Errorf("stty %s: %v (%s)", port, err, string(out))
	}
	return &serialConn{fd: fd}, nil
}

func (s *serialConn) Close() {
	syscall.Close(s.fd)
}

func (s *serialConn) writeAll(b []byte) error {
	for len(b) > 0 {
		n, err := syscall.Write(s.fd, b)
		if err != nil {
			if errors.Is(err, syscall.EAGAIN) {
				time.Sleep(2 * time.Millisecond)
				continue
			}
			return err
		}
		b = b[n:]
	}
	return nil
}

func (s *serialConn) drain(timeout time.Duration) string {
	var out bytes.Buffer
	buf := make([]byte, 4096)
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		n, err := syscall.Read(s.fd, buf)
		if n > 0 {
			out.Write(buf[:n])
			deadline = time.Now().Add(120 * time.Millisecond)
			continue
		}
		if err != nil && !errors.Is(err, syscall.EAGAIN) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	return out.String()
}

func (s *serialConn) ensureShell() error {
	if err := s.writeAll([]byte("\r\n")); err != nil {
		return err
	}
	txt := s.drain(500 * time.Millisecond)
	if strings.Contains(txt, "login:") {
		if err := s.writeAll([]byte("root\r\n")); err != nil {
			return err
		}
		txt = s.drain(600 * time.Millisecond)
		if strings.Contains(txt, "Password:") {
			if err := s.writeAll([]byte("root\r\n")); err != nil {
				return err
			}
			s.drain(600 * time.Millisecond)
		}
	}
	return nil
}

func (s *serialConn) runCmd(cmd string, timeout time.Duration) (string, error) {
	marker := "===PIBG_END==="
	full := cmd + "; echo " + marker + "\n"
	if err := s.writeAll([]byte(full)); err != nil {
		return "", err
	}
	var out bytes.Buffer
	buf := make([]byte, 8192)
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		n, err := syscall.Read(s.fd, buf)
		if n > 0 {
			out.Write(buf[:n])
			if strings.Count(out.String(), marker) >= 2 {
				time.Sleep(80 * time.Millisecond)
				out.WriteString(s.drain(80 * time.Millisecond))
				break
			}
			continue
		}
		if err != nil && !errors.Is(err, syscall.EAGAIN) {
			return out.String(), err
		}
		time.Sleep(10 * time.Millisecond)
	}
	return out.String(), nil
}

func findPort(explicit string) (string, error) {
	if explicit != "" {
		return explicit, nil
	}
	matches, _ := filepath.Glob("/dev/cu.usbmodem*")
	if len(matches) == 0 {
		return "", errors.New("no /dev/cu.usbmodem* device found (is the Pi plugged in?)")
	}
	return matches[0], nil
}

func main() {
	portFlag := flag.String("port", "", "Serial port path (auto-detects /dev/cu.usbmodem* if empty)")
	inFlag := flag.String("in", "", "Input background image (PNG or JPEG) to convert/upload")
	outFlag := flag.String("out", "", "If set, write converted JPEG to this local path instead of uploading")
	destFlag := flag.String("dest", "/boot/bg.jpg", "Destination path on Pi")
	widthFlag := flag.Int("width", 1920, "Target width when converting image")
	heightFlag := flag.Int("height", 1080, "Target height when converting image")
	qualityFlag := flag.Int("quality", 88, "JPEG quality (1..100)")
	rawFlag := flag.Bool("raw", false, "Upload input file as-is without resizing/re-encoding")
	cmdFlag := flag.String("cmd", "", "Run a greenscreen-ctl command on the Pi (e.g. 'status', 'on', 'off', 'key auto', 'save')")
	presetFlag := flag.String("preset", "", "Apply lighting preset on Pi: day | night | warm | cloudy (sets WB + center-weighted auto-exposure + key auto)")
	camFlag := flag.String("cam", "", "Apply comma-separated v4l2-ctl controls on /dev/video0 (e.g. 'white_balance_auto_preset=6,brightness=52')")
	noReload := flag.Bool("no-reload", false, "Skip calling 'greenscreen-ctl reload' after upload")
	flag.Parse()

	if *inFlag == "" && *cmdFlag == "" && *presetFlag == "" && *camFlag == "" {
		fmt.Fprintf(os.Stderr, "Usage: piwebcam-bg -in <image.png|jpg> [-port /dev/cu.usbmodem*] [-dest /boot/bg.jpg]\n")
		fmt.Fprintf(os.Stderr, "       piwebcam-bg -in <image.png|jpg> -out <local.jpg>\n")
		fmt.Fprintf(os.Stderr, "       piwebcam-bg -cmd \"status | on | off | key auto | tol 14 22 | choke 1 | blur 1 | spill 75 | save\"\n")
		fmt.Fprintf(os.Stderr, "       piwebcam-bg -preset day|night|warm|cloudy\n")
		fmt.Fprintf(os.Stderr, "       piwebcam-bg -cam \"white_balance_auto_preset=6,auto_exposure=0\"\n")
		flag.PrintDefaults()
		os.Exit(1)
	}

	var data []byte
	if *inFlag != "" {
		var err error
		data, err = prepareJPEG(*inFlag, *widthFlag, *heightFlag, *qualityFlag, *rawFlag)
		if err != nil {
			fmt.Fprintf(os.Stderr, "error: %v\n", err)
			os.Exit(1)
		}
		if *outFlag != "" {
			if err := os.WriteFile(*outFlag, data, 0644); err != nil {
				fmt.Fprintf(os.Stderr, "write %s: %v\n", *outFlag, err)
				os.Exit(1)
			}
			fmt.Printf("Wrote %s (%d bytes)\n", *outFlag, len(data))
			if *cmdFlag == "" {
				return
			}
		}
	}

	port, err := findPort(*portFlag)
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		os.Exit(1)
	}
	fmt.Printf("Connecting to %s...\n", port)
	conn, err := openSerial(port)
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		os.Exit(1)
	}
	defer conn.Close()

	if err := conn.ensureShell(); err != nil {
		fmt.Fprintf(os.Stderr, "shell init: %v\n", err)
		os.Exit(1)
	}

	if len(data) > 0 && *outFlag == "" {
		sum := sha256.Sum256(data)
		wantHash := hex.EncodeToString(sum[:])
		b64 := base64.StdEncoding.EncodeToString(data)

		fmt.Printf("Uploading %d bytes (%d base64 chars, sha256=%s...) to %s\n",
			len(data), len(b64), wantHash[:12], *destFlag)

		if _, err := conn.runCmd("rm -f /tmp/bg.b64", 5*time.Second); err != nil {
			fmt.Fprintf(os.Stderr, "cleanup: %v\n", err)
			os.Exit(1)
		}

		const chunkSize = 512
		for i := 0; i < len(b64); i += chunkSize {
			end := i + chunkSize
			if end > len(b64) {
				end = len(b64)
			}
			line := fmt.Sprintf("printf '%%s' '%s' >> /tmp/bg.b64\n", b64[i:end])
			if err := conn.writeAll([]byte(line)); err != nil {
				fmt.Fprintf(os.Stderr, "write chunk: %v\n", err)
				os.Exit(1)
			}
			time.Sleep(12 * time.Millisecond)
			conn.drain(8 * time.Millisecond)
		}
		time.Sleep(200 * time.Millisecond)
		conn.drain(200 * time.Millisecond)

		installCmd := fmt.Sprintf(
			"mount -o remount,rw /boot 2>/dev/null; base64 -d /tmp/bg.b64 > %s && sync && sha256sum %s; rm -f /tmp/bg.b64; mount -o remount,ro /boot 2>/dev/null",
			*destFlag, *destFlag,
		)
		out, err := conn.runCmd(installCmd, 15*time.Second)
		if err != nil {
			fmt.Fprintf(os.Stderr, "install failed: %v\n%s\n", err, out)
			os.Exit(1)
		}
		if !strings.Contains(out, wantHash) {
			fmt.Fprintf(os.Stderr, "SHA-256 mismatch!\nExpected: %s\nPi output:\n%s\n", wantHash, out)
			os.Exit(1)
		}
		fmt.Printf("Verified upload to %s (sha256 OK)\n", *destFlag)

		if !*noReload {
			reloadOut, _ := conn.runCmd(fmt.Sprintf("if [ -x /usr/bin/greenscreen-ctl ]; then /usr/bin/greenscreen-ctl bg %s; fi", *destFlag), 10*time.Second)
			for _, line := range strings.Split(reloadOut, "\n") {
				line = strings.TrimSpace(line)
				if strings.HasPrefix(line, "ok:") || strings.HasPrefix(line, "warn:") || strings.HasPrefix(line, "err:") {
					fmt.Println(line)
				}
			}
		}
	}

	if *presetFlag != "" {
		wb := -1
		switch strings.ToLower(*presetFlag) {
		case "day", "daylight":
			wb = 6
		case "night", "fluorescent":
			wb = 3
		case "warm", "incandescent":
			wb = 2
		case "cloudy":
			wb = 8
		default:
			fmt.Fprintf(os.Stderr, "unknown preset %q (use: day, night, warm, cloudy)\n", *presetFlag)
			os.Exit(1)
		}
		v4l2Cmd := fmt.Sprintf(
			"/usr/bin/v4l2-ctl -d /dev/video0 -c white_balance_auto_preset=%d,auto_exposure=0,exposure_metering_mode=1,iso_sensitivity_auto=1,brightness=52,saturation=4,sharpness=20 && "+
				"if [ -x /usr/bin/greenscreen-ctl ]; then /usr/bin/greenscreen-ctl key auto; fi",
			wb,
		)
		out, err := conn.runCmd(v4l2Cmd, 10*time.Second)
		if err != nil {
			fmt.Fprintf(os.Stderr, "preset error: %v\n%s\n", err, out)
			os.Exit(1)
		}
		fmt.Printf("Applied preset '%s' (white_balance_auto_preset=%d, center-weighted auto-exposure, key auto)\n", *presetFlag, wb)
	}

	if *camFlag != "" {
		v4l2Cmd := fmt.Sprintf("/usr/bin/v4l2-ctl -d /dev/video0 -c %s", *camFlag)
		out, err := conn.runCmd(v4l2Cmd, 10*time.Second)
		if err != nil {
			fmt.Fprintf(os.Stderr, "cam error: %v\n%s\n", err, out)
			os.Exit(1)
		}
		fmt.Printf("Applied camera controls: %s\n", *camFlag)
	}

	if *cmdFlag != "" {
		out, err := conn.runCmd("/usr/bin/greenscreen-ctl "+*cmdFlag, 10*time.Second)
		if err != nil {
			fmt.Fprintf(os.Stderr, "cmd error: %v\n", err)
			os.Exit(1)
		}
		// Print lines between echoed command and marker
		lines := strings.Split(out, "\n")
		for _, line := range lines {
			t := strings.TrimSpace(line)
			if t == "" || strings.Contains(t, "===PIBG_END===") || strings.HasPrefix(t, "/usr/bin/greenscreen-ctl") || t == "#" {
				continue
			}
			fmt.Println(t)
		}
	}
}
