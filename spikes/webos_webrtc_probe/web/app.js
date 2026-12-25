(function () {
  "use strict";

  const video = document.getElementById("remoteVideo");
  const overlay = document.getElementById("overlay");
  const toggleBtn = document.getElementById("toggleBtn");
  const stateBadge = document.getElementById("stateBadge");
  const alertBox = document.getElementById("alertBox");
  const logEl = document.getElementById("log");
  const profileSelect = document.getElementById("profileSelect");
  const reconnectBtn = document.getElementById("reconnectBtn");
  const unmuteBtn = document.getElementById("unmuteBtn");
  const fullscreenBtn = document.getElementById("fullscreenBtn");

  const stOrigin = document.getElementById("stOrigin");
  const stSecure = document.getElementById("stSecure");
  const stWs = document.getElementById("stWs");
  const stIce = document.getElementById("stIce");
  const stVideo = document.getElementById("stVideo");
  const stFrames = document.getElementById("stFrames");
  const stJitter = document.getElementById("stJitter");
  const stBitrate = document.getElementById("stBitrate");
  const stAudio = document.getElementById("stAudio");
  const stCodec = document.getElementById("stCodec");
  const stClock = document.getElementById("stClock");
  const stLoss = document.getElementById("stLoss");

  const urlParams = new URLSearchParams(window.location.search);
  const initialProfile = urlParams.get("profile");
  if (initialProfile) {
    for (let i = 0; i < profileSelect.options.length; i++) {
      if (profileSelect.options[i].value.toLowerCase() === initialProfile.toLowerCase()) {
        profileSelect.selectedIndex = i;
        break;
      }
    }
  }

  let ws = null;
  let pc = null;
  let statsTimer = null;
  let reconnectTimer = null;
  let prevVideoBytes = 0;
  let prevStatsTs = 0;
  let prevFramesDecoded = 0;
  let prevJitterDelay = 0;
  let prevJitterEmitted = 0;
  let intentionalClose = false;

  function log(msg) {
    const line = "[" + new Date().toISOString().slice(11, 23) + "] " + msg;
    logEl.textContent = (logEl.textContent ? logEl.textContent + "\n" : "") + line;
    const lines = logEl.textContent.split("\n");
    if (lines.length > 30) {
      logEl.textContent = lines.slice(-30).join("\n");
    }
    logEl.scrollTop = logEl.scrollHeight;
  }

  function setAlert(msg) {
    if (!msg) {
      alertBox.style.display = "none";
      alertBox.textContent = "";
      return;
    }
    alertBox.style.display = "block";
    alertBox.textContent = msg;
    log("ALERT: " + msg);
  }

  function setBadge(text, kind) {
    stateBadge.textContent = text;
    stateBadge.className = "badge " + kind;
  }

  function updateClock() {
    stClock.textContent = String(Date.now() % 1000000).padStart(6, "0");
    requestAnimationFrame(updateClock);
  }
  requestAnimationFrame(updateClock);

  stOrigin.textContent = location.protocol + "//" + location.host;
  stSecure.textContent = window.isSecureContext ? "yes" : "no (plain HTTP)";

  // Check RTCPeerConnection availability right away (critical Phase 0 finding for webOS).
  const PeerConn = window.RTCPeerConnection || window.webkitRTCPeerConnection;
  if (!PeerConn) {
    setBadge("no webrtc", "err");
    setAlert("RTCPeerConnection is undefined in this browser context (" +
             location.protocol + "). Try launching the probe with --tls and opening https://.");
    return;
  }

  function cleanupPeer() {
    if (statsTimer) {
      clearInterval(statsTimer);
      statsTimer = null;
    }
    if (pc) {
      try { pc.onicecandidate = null; pc.ontrack = null; pc.close(); } catch (e) {}
      pc = null;
    }
    if (ws) {
      try { ws.onclose = null; ws.onerror = null; ws.close(); } catch (e) {}
      ws = null;
    }
    prevVideoBytes = 0;
    prevStatsTs = 0;
    prevFramesDecoded = 0;
    prevJitterDelay = 0;
    prevJitterEmitted = 0;
  }

  function scheduleReconnect(delayMs) {
    if (reconnectTimer) clearTimeout(reconnectTimer);
    reconnectTimer = setTimeout(function () {
      reconnectTimer = null;
      connect();
    }, delayMs);
  }

  function createPeerConnection() {
    const conn = new PeerConn({ iceServers: [] });
    pc = conn;

    const stream = new MediaStream();
    video.srcObject = stream;

    conn.ontrack = function (ev) {
      log("track received: " + ev.track.kind);
      stream.addTrack(ev.track);
      const p = video.play();
      if (p && typeof p.catch === "function") {
        p.catch(function (err) {
          log("autoplay blocked (" + err.name + "); muting & retrying");
          video.muted = true;
          video.play().catch(function () {});
          setAlert("Audio autoplay blocked by browser policy. Click 'Unmute Audio' (or press OK).");
        });
      }
    };

    conn.oniceconnectionstatechange = function () {
      const s = conn.iceConnectionState;
      stIce.textContent = s;
      log("iceConnectionState = " + s);
      if (s === "connected" || s === "completed") {
        setBadge("live", "ok");
      } else if (s === "failed" || s === "disconnected") {
        setBadge(s, "err");
        if (!intentionalClose) scheduleReconnect(2000);
      } else {
        setBadge(s, "warn");
      }
    };

    conn.onicecandidate = function (ev) {
      if (ev.candidate && ws && ws.readyState === WebSocket.OPEN) {
        ws.send(JSON.stringify({
          type: "candidate",
          candidate: ev.candidate.candidate,
          mid: ev.candidate.sdpMid || ""
        }));
      }
    };

    statsTimer = setInterval(pollStats, 1000);
    return conn;
  }

  async function pollStats() {
    if (!pc || typeof pc.getStats !== "function") return;
    try {
      const report = await pc.getStats();
      let vLoss = 0, aLoss = 0;
      let aBytes = 0, aPkts = 0;
      let codecMap = {};
      let vCodecId = null;

      report.forEach(function (stat) {
        if (stat.type === "codec") {
          codecMap[stat.id] = stat;
        }
      });

      report.forEach(function (stat) {
        if (stat.type === "inbound-rtp" && (stat.kind === "video" || stat.mediaType === "video")) {
          vLoss = stat.packetsLost || 0;
          vCodecId = stat.codecId || null;
          const decoded = stat.framesDecoded || 0;
          const dropped = stat.framesDropped || 0;
          const w = stat.frameWidth || video.videoWidth || 0;
          const h = stat.frameHeight || video.videoHeight || 0;

          let fps = 0;
          let mbps = 0;
          if (prevStatsTs > 0 && stat.timestamp > prevStatsTs) {
            const dtSec = (stat.timestamp - prevStatsTs) / 1000.0;
            fps = (decoded - prevFramesDecoded) / dtSec;
            mbps = ((stat.bytesReceived - prevVideoBytes) * 8) / (dtSec * 1e6);
          }
          prevStatsTs = stat.timestamp;
          prevVideoBytes = stat.bytesReceived || 0;
          prevFramesDecoded = decoded;

          stVideo.textContent = (w && h ? w + "x" + h : "-") + " @ " + fps.toFixed(1);
          stFrames.textContent = decoded + " / " + dropped;
          stBitrate.textContent = mbps.toFixed(2);

          if (typeof stat.jitterBufferDelay === "number" &&
              typeof stat.jitterBufferEmittedCount === "number") {
            const dDelay = stat.jitterBufferDelay - prevJitterDelay;
            const dEmit = stat.jitterBufferEmittedCount - prevJitterEmitted;
            prevJitterDelay = stat.jitterBufferDelay;
            prevJitterEmitted = stat.jitterBufferEmittedCount;
            if (dEmit > 0) {
              stJitter.textContent = ((dDelay / dEmit) * 1000).toFixed(1);
            }
          }
        } else if (stat.type === "inbound-rtp" && (stat.kind === "audio" || stat.mediaType === "audio")) {
          aLoss = stat.packetsLost || 0;
          aBytes = stat.bytesReceived || 0;
          aPkts = stat.packetsReceived || 0;
        }
      });

      stAudio.textContent = aBytes + " B / " + aPkts;
      stLoss.textContent = vLoss + " / " + aLoss;

      if (vCodecId && codecMap[vCodecId]) {
        const c = codecMap[vCodecId];
        stCodec.textContent = (c.sdpFmtpLine || c.mimeType || "-").replace("packetization-mode=1;", "");
      }
    } catch (e) {
      // Ignore transient stats errors during close.
    }
  }

  function extractFmtpFromSdp(sdp) {
    const m = sdp.match(/a=fmtp:\d+\s+([^\r\n]*profile-level-id=[^\r\n]*)/i);
    if (m) {
      const p = m[1].match(/profile-level-id=([0-9a-fA-F]+)/i);
      if (p) return p[1];
    }
    return "-";
  }

  function connect() {
    intentionalClose = false;
    cleanupPeer();
    setAlert("");
    setBadge("connecting", "warn");

    const wsProto = location.protocol === "https:" ? "wss:" : "ws:";
    const wsUrl = wsProto + "//" + location.host + "/ws";
    stWs.textContent = "connecting";
    log("opening " + wsUrl);

    try {
      ws = new WebSocket(wsUrl);
    } catch (err) {
      stWs.textContent = "error";
      setBadge("ws error", "err");
      setAlert("WebSocket creation failed: " + err.message);
      scheduleReconnect(3000);
      return;
    }

    ws.onopen = function () {
      stWs.textContent = "open";
      const profile = profileSelect.value;
      log("ws open; requesting profile=" + profile);
      ws.send(JSON.stringify({ type: "hello", profile: profile }));
    };

    ws.onmessage = async function (ev) {
      let msg;
      try { msg = JSON.parse(ev.data); } catch (e) { return; }

      if (msg.type === "offer") {
        log("offer received (profile-level-id=" + extractFmtpFromSdp(msg.sdp) + ")");
        const conn = createPeerConnection();
        try {
          await conn.setRemoteDescription({ type: "offer", sdp: msg.sdp });
          const answer = await conn.createAnswer();
          await conn.setLocalDescription(answer);
          if (ws && ws.readyState === WebSocket.OPEN) {
            ws.send(JSON.stringify({ type: "answer", sdp: answer.sdp }));
            log("answer sent (accepted profile-level-id=" + extractFmtpFromSdp(answer.sdp) + ")");
          }
        } catch (err) {
          setBadge("sdp error", "err");
          setAlert("SDP negotiation failed: " + err.message);
        }
      } else if (msg.type === "candidate" && pc) {
        try {
          await pc.addIceCandidate({ candidate: msg.candidate, sdpMid: msg.mid || "0" });
        } catch (e) {}
      } else if (msg.type === "error") {
        setBadge("server err", "err");
        setAlert(msg.message || "Server reported an error");
      }
    };

    ws.onerror = function () {
      stWs.textContent = "error";
      setAlert("WebSocket error on " + wsUrl + ". If using self-signed TLS, accept the cert in browser first.");
    };

    ws.onclose = function () {
      stWs.textContent = "closed";
      log("ws closed");
      if (!intentionalClose) {
        setBadge("reconnecting", "warn");
        scheduleReconnect(2000);
      }
    };
  }

  reconnectBtn.addEventListener("click", function () {
    intentionalClose = true;
    connect();
  });

  profileSelect.addEventListener("change", function () {
    intentionalClose = true;
    connect();
  });

  unmuteBtn.addEventListener("click", function () {
    video.muted = !video.muted;
    unmuteBtn.textContent = video.muted ? "Unmute Audio" : "Mute Audio";
    video.play().catch(function () {});
    setAlert("");
  });

  fullscreenBtn.addEventListener("click", function () {
    const el = document.documentElement;
    if (!document.fullscreenElement) {
      if (el.requestFullscreen) el.requestFullscreen();
      else if (el.webkitRequestFullscreen) el.webkitRequestFullscreen();
    } else if (document.exitFullscreen) {
      document.exitFullscreen();
    }
  });

  function toggleHud() {
    const hidden = overlay.classList.toggle("hidden");
    toggleBtn.textContent = hidden ? "Show HUD (H)" : "Hide HUD (H)";
  }

  toggleBtn.addEventListener("click", toggleHud);
  document.addEventListener("keydown", function (ev) {
    if (ev.key === "h" || ev.key === "H") toggleHud();
  });

  connect();
})();
