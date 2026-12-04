#!/usr/bin/env bash
# audio_verify.sh — Receive and verify audio from venc UDP output
#
# Every backend sends audio as RTP (PT 110 for PCM by default), on a dedicated
# audioPort or shared with udp:// or unix:// video.
# Uses GStreamer or ffmpeg depending on what's available.
#
# Usage:
#   ./audio_verify.sh [options]
#
# Options:
#   --port PORT        UDP listen port (default: 5600, or audioPort if set)
#   --codec CODEC      Audio codec: pcm, g711a, g711u, g726 (default: pcm)
#   --rate RATE        Sample rate in Hz (default: 16000)
#   --channels CH      Channel count: 1 or 2 (default: 1)
#   --duration SEC     Recording duration in seconds (default: 5)
#   --output FILE      Output file (default: /tmp/venc_audio_test.wav)
#   --play             Play audio through speakers instead of saving
#   --tool TOOL        Force tool: gstreamer or ffmpeg (default: auto-detect)
#   --dump             Hex-dump raw UDP packets (for debugging)
#   -h, --help         Show this help
#
# Examples:
#   # Listen on port 5600 for RTP PCM audio, save 5s to WAV:
#   ./audio_verify.sh --port 5600 --codec pcm --rate 16000
#
#   # Listen on dedicated audio port for G.711 A-law, play live:
#   ./audio_verify.sh --port 5700 --codec g711a --rate 8000 --play
#
#   # Debug: hex-dump first packets on shared video port:
#   ./audio_verify.sh --port 5600 --dump --duration 2
#
set -euo pipefail

PORT=5600
CODEC=pcm
RATE=16000
CHANNELS=1
DURATION=5
OUTPUT=/tmp/venc_audio_test.wav
PLAY=0
TOOL=auto
DUMP=0

while [[ $# -gt 0 ]]; do
	case "$1" in
		--port)      PORT="$2"; shift 2 ;;
		--codec)     CODEC="$2"; shift 2 ;;
		--rate)      RATE="$2"; shift 2 ;;
		--channels)  CHANNELS="$2"; shift 2 ;;
		--duration)  DURATION="$2"; shift 2 ;;
		--output)    OUTPUT="$2"; shift 2 ;;
		--play)      PLAY=1; shift ;;
		--tool)      TOOL="$2"; shift 2 ;;
		--dump)      DUMP=1; shift ;;
		-h|--help)
			sed -n '2,/^$/s/^# \?//p' "$0"
			exit 0 ;;
		*) echo "Unknown option: $1"; exit 1 ;;
	esac
done

# ── Tool detection ───────────────────────────────────────────────────

has_gst() { command -v gst-launch-1.0 >/dev/null 2>&1; }
has_ffmpeg() { command -v ffmpeg >/dev/null 2>&1; }
has_socat() { command -v socat >/dev/null 2>&1; }

if [[ "$TOOL" == "auto" ]]; then
	if has_gst; then
		TOOL=gstreamer
	elif has_ffmpeg; then
		TOOL=ffmpeg
	else
		echo "ERROR: Neither gst-launch-1.0 nor ffmpeg found."
		echo "Install GStreamer: apt install gstreamer1.0-tools gstreamer1.0-plugins-good"
		echo "  or ffmpeg:      apt install ffmpeg"
		exit 1
	fi
fi

echo "=== venc audio verification ==="
echo "  Port:     $PORT"
echo "  Codec:    $CODEC"
echo "  Rate:     $RATE Hz"
echo "  Channels: $CHANNELS"
echo "  Duration: ${DURATION}s"
echo "  Tool:     $TOOL"
if [[ $PLAY -eq 1 ]]; then
	echo "  Output:   [speakers]"
else
	echo "  Output:   $OUTPUT"
fi
echo ""

# ── Hex dump mode ────────────────────────────────────────────────────

if [[ $DUMP -eq 1 ]]; then
	echo "Listening for UDP packets on port $PORT (${DURATION}s)..."
	echo "Tip: First byte 0x80 = RTP"
	echo ""
	if has_socat; then
		timeout "$DURATION" socat -x UDP-LISTEN:"$PORT",reuseaddr /dev/null 2>&1 || true
	elif command -v tcpdump >/dev/null 2>&1; then
		timeout "$DURATION" tcpdump -i any -X -c 20 "udp port $PORT" 2>&1 || true
	else
		echo "ERROR: Need socat or tcpdump for --dump mode"
		echo "  apt install socat   OR   apt install tcpdump"
		exit 1
	fi
	exit 0
fi

# ── Map codec to GStreamer/ffmpeg parameters ─────────────────────────

# RTP payload type (all use dynamic PT 110 from our implementation)
RTP_PT=110

# GStreamer caps and depayloader
gst_caps=""
gst_depay=""
gst_decode=""

# ffmpeg SDP parameters
ffmpeg_encoding=""
ffmpeg_fmtp=""

case "$CODEC" in
	pcm)
		# 16-bit signed little-endian PCM
		# RTP clock rate = sample rate
		gst_caps="application/x-rtp,media=audio,clock-rate=${RATE},encoding-name=L16,payload=${RTP_PT},channels=${CHANNELS}"
		gst_depay="rtpL16depay"
		gst_decode="audioconvert"
		ffmpeg_encoding="L16"
		;;
	g711a)
		# G.711 A-law (8-bit, typically 8kHz)
		gst_caps="application/x-rtp,media=audio,clock-rate=${RATE},encoding-name=PCMA,payload=${RTP_PT},channels=${CHANNELS}"
		gst_depay="rtppcmadepay"
		gst_decode="alawdec ! audioconvert"
		ffmpeg_encoding="PCMA"
		;;
	g711u)
		# G.711 μ-law (8-bit, typically 8kHz)
		gst_caps="application/x-rtp,media=audio,clock-rate=${RATE},encoding-name=PCMU,payload=${RTP_PT},channels=${CHANNELS}"
		gst_depay="rtppcmudepay"
		gst_decode="mulawdec ! audioconvert"
		ffmpeg_encoding="PCMU"
		;;
	g726)
		# G.726 ADPCM 32kbps
		gst_caps="application/x-rtp,media=audio,clock-rate=${RATE},encoding-name=G726-32,payload=${RTP_PT},channels=${CHANNELS}"
		gst_depay="rtpg726depay"
		gst_decode="audioconvert"
		ffmpeg_encoding="G726-32"
		;;
	*)
		echo "ERROR: Unknown codec '$CODEC' (expected: pcm, g711a, g711u, g726)"
		exit 1
		;;
esac

# ── RTP mode — GStreamer pipeline ────────────────────────────────────

if [[ "$TOOL" == "gstreamer" ]]; then
	if [[ $PLAY -eq 1 ]]; then
		SINK="autoaudiosink"
	else
		SINK="wavenc ! filesink location=$OUTPUT"
	fi

	echo "Starting GStreamer RTP receiver..."
	echo "  Waiting for audio on UDP port $PORT..."
	echo "  Press Ctrl+C to stop (or wait ${DURATION}s)"
	echo ""

	# Run with timeout
	set +e
	timeout "$DURATION" gst-launch-1.0 -e \
		udpsrc port="$PORT" caps="$gst_caps" \
		! "$gst_depay" \
		! $gst_decode \
		! audioresample \
		! $SINK \
		2>&1
	GST_RET=$?
	set -e

	if [[ $PLAY -eq 0 ]]; then
		if [[ -f "$OUTPUT" ]]; then
			SIZE=$(stat -c%s "$OUTPUT" 2>/dev/null || echo 0)
			echo ""
			echo "Saved: $OUTPUT ($SIZE bytes)"
			echo "Play:  ffplay $OUTPUT  or  gst-launch-1.0 filesrc location=$OUTPUT ! wavparse ! autoaudiosink"

			# Quick sanity check
			if [[ "$SIZE" -lt 100 ]]; then
				echo ""
				echo "WARNING: Output file is very small ($SIZE bytes)."
				echo "  - Is venc running with audio.enabled=true?"
				echo "  - Is the destination IP correct?"
			fi
		else
			echo "WARNING: No output file created. No audio data received."
		fi
	fi
	exit 0
fi

# ── RTP mode — ffmpeg pipeline ───────────────────────────────────────

if [[ "$TOOL" == "ffmpeg" ]]; then
	# ffmpeg needs an SDP file to receive RTP
	SDP_FILE="/tmp/venc_audio_$$.sdp"
	cat > "$SDP_FILE" <<-ENDSDP
	v=0
	o=- 0 0 IN IP4 127.0.0.1
	s=venc audio test
	c=IN IP4 127.0.0.1
	t=0 0
	m=audio $PORT RTP/AVP $RTP_PT
	a=rtpmap:$RTP_PT $ffmpeg_encoding/$RATE/$CHANNELS
	ENDSDP
	# Remove leading tabs from heredoc
	sed -i 's/^\t//' "$SDP_FILE"

	if [[ $PLAY -eq 1 ]]; then
		FFOUT="-f pulse default"
		if ! command -v pactl >/dev/null 2>&1; then
			FFOUT="-f alsa default"
		fi
	else
		FFOUT="$OUTPUT"
	fi

	echo "Starting ffmpeg RTP receiver..."
	echo "  SDP: $SDP_FILE"
	echo "  Waiting for audio on UDP port $PORT..."
	echo "  Press Ctrl+C to stop (or wait ${DURATION}s)"
	echo ""

	set +e
	timeout "$DURATION" ffmpeg -y -protocol_whitelist file,udp,rtp \
		-i "$SDP_FILE" \
		-acodec pcm_s16le \
		-t "$DURATION" \
		$FFOUT \
		2>&1
	set -e

	rm -f "$SDP_FILE"

	if [[ $PLAY -eq 0 && -f "$OUTPUT" ]]; then
		SIZE=$(stat -c%s "$OUTPUT" 2>/dev/null || echo 0)
		echo ""
		echo "Saved: $OUTPUT ($SIZE bytes)"
		echo "Play:  ffplay $OUTPUT"
	fi
	exit 0
fi

echo "ERROR: Unknown tool '$TOOL'"
exit 1
