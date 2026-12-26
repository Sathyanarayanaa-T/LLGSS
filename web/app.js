(function () {
  "use strict";

  var video = document.getElementById("video");
  var hud = document.getElementById("hud");
  var toggleHudBtn = document.getElementById("toggleHudBtn");
  var keyframeBtn = document.getElementById("keyframeBtn");
  var unmuteBtn = document.getElementById("unmuteBtn");

  var statWs = document.getElementById("statWs");
  var statIce = document.getElementById("statIce");
  var statConn = document.getElementById("statConn");
  var statRes = document.getElementById("statRes");
  var statFps = document.getElementById("statFps");
  var statFrames = document.getElementById("statFrames");
  var statAudio = document.getElementById("statAudio");
  var statProfile = document.getElementById("statProfile");
  var statHostCap = document.getElementById("statHostCap");
  var statHostEnc = document.getElementById("statHostEnc");
  var statBitrate = document.getElementById("statBitrate");
  var statEncoder = document.getElementById("statEncoder");
  var statZeroCopy = document.getElementById("statZeroCopy");
  var statPliIdr = document.getElementById("statPliIdr");

  var ws = null;
  var pc = null;
  var remoteStream = null;
  var reconnectTimer = null;
  var statsTimer = null;
  var metricsTimer = null;
  var reconnectDelayMs = 1000;
  var maxReconnectDelayMs = 8000;
  var destroyed = false;

  var lastFramesDecoded = 0;
  var lastStatsTimeMs = 0;
  var lastJitterDelay = 0;
  var lastJitterCount = 0;
  var negotiatedProfile = "-";

  function getRequestedProfile() {
    var params = new URLSearchParams(window.location.search);
    var p = params.get("profile");
    if (p) {
      return p.toLowerCase();
    }
    return "auto";
  }

  function extractH264Profile(sdp) {
    if (!sdp) {
      return "-";
    }
    var lines = sdp.split(/\r?\n/);
    var inVideo = false;
    var h264Pt = null;
    for (var i = 0; i < lines.length; i++) {
      var line = lines[i];
      if (line.indexOf("m=video ") === 0) {
        inVideo = true;
        continue;
      }
      if (line.indexOf("m=") === 0 && inVideo) {
        break;
      }
      if (!inVideo) {
        continue;
      }
      var rtpMatch = line.match(/^a=rtpmap:(\d+)\s+H264\/90000/i);
      if (rtpMatch && h264Pt === null) {
        h264Pt = rtpMatch[1];
      }
      if (h264Pt !== null && line.indexOf("a=fmtp:" + h264Pt + " ") === 0) {
        var profMatch = line.match(/profile-level-id=([0-9a-fA-F]{6})/);
        if (profMatch) {
          return profMatch[1].toLowerCase();
        }
      }
    }
    return "-";
  }

  function setText(el, val) {
    if (el) {
      el.textContent = String(val);
    }
  }

  function tryPlayVideo() {
    if (!video) {
      return;
    }
    video.muted = false;
    var playPromise = video.play();
    if (playPromise && typeof playPromise.then === "function") {
      playPromise.then(function () {
        unmuteBtn.classList.add("hidden");
      }).catch(function () {
        video.muted = true;
        var mutedPromise = video.play();
        if (mutedPromise && typeof mutedPromise.catch === "function") {
          mutedPromise.catch(function () {});
        }
        unmuteBtn.classList.remove("hidden");
      });
    }
  }

  function unmuteAudio() {
    video.muted = false;
    var p = video.play();
    if (p && typeof p.catch === "function") {
      p.catch(function () {});
    }
    unmuteBtn.classList.add("hidden");
  }

  function pollHostMetrics() {
    if (!hud || hud.classList.contains("hidden") || typeof fetch !== "function") {
      return;
    }
    fetch("/metrics", { cache: "no-store" }).then(function (resp) {
      if (!resp || !resp.ok) {
        return null;
      }
      return resp.json();
    }).then(function (m) {
      if (!m) {
        return;
      }
      if (typeof m.capture_ms_p95 === "number") {
        setText(statHostCap, m.capture_ms_p95.toFixed(2) + " ms");
      }
      if (typeof m.encode_ms_p95 === "number") {
        setText(statHostEnc, m.encode_ms_p95.toFixed(2) + " ms");
      }
      if (typeof m.current_bitrate_kbps === "number") {
        setText(statBitrate, (m.current_bitrate_kbps / 1000).toFixed(1) + " Mbps");
      }
      if (typeof m.active_encoder === "string" && m.active_encoder.length > 0) {
        setText(statEncoder, m.active_encoder);
      }
      if (typeof m.zero_copy_active === "boolean") {
        setText(statZeroCopy, m.zero_copy_active ? "yes" : "no");
      }
      if (typeof m.pli_count === "number" && typeof m.idr_count === "number") {
        setText(statPliIdr, m.pli_count + " / " + m.idr_count);
      }
    }).catch(function () {});
  }

  function startMetricsPolling() {
    if (metricsTimer) {
      clearInterval(metricsTimer);
    }
    pollHostMetrics();
    metricsTimer = setInterval(pollHostMetrics, 1000);
  }

  function stopMetricsPolling() {
    if (metricsTimer) {
      clearInterval(metricsTimer);
      metricsTimer = null;
    }
  }

  function cleanupPeer() {
    if (statsTimer) {
      clearInterval(statsTimer);
      statsTimer = null;
    }
    if (pc) {
      try {
        pc.ontrack = null;
        pc.onicecandidate = null;
        pc.oniceconnectionstatechange = null;
        pc.onconnectionstatechange = null;
        pc.ondatachannel = null;
        pc.close();
      } catch (e) {}
      pc = null;
    }
    remoteStream = null;
    lastFramesDecoded = 0;
    lastStatsTimeMs = 0;
    lastJitterDelay = 0;
    lastJitterCount = 0;
    setText(statIce, "closed");
    setText(statConn, "closed");
    setText(statAudio, "none");
  }

  function sendJson(obj) {
    if (ws && ws.readyState === WebSocket.OPEN) {
      ws.send(JSON.stringify(obj));
    }
  }

  function startStatsPolling() {
    if (statsTimer) {
      clearInterval(statsTimer);
    }
    statsTimer = setInterval(function () {
      if (!pc) {
        return;
      }
      setText(statRes, (video.videoWidth || 0) + "x" + (video.videoHeight || 0));

      if (remoteStream) {
        var audioTracks = remoteStream.getAudioTracks();
        if (audioTracks.length > 0) {
          var t = audioTracks[0];
          setText(statAudio, t.readyState + (video.muted ? " (muted)" : ""));
        } else {
          setText(statAudio, "none");
        }
      }

      if (typeof pc.getStats === "function") {
        pc.getStats().then(function (stats) {
          var nowMs = performance.now();
          stats.forEach(function (report) {
            if (report.type === "inbound-rtp" && report.kind === "video") {
              var decoded = typeof report.framesDecoded === "number" ? report.framesDecoded : 0;
              var jbDelay = typeof report.jitterBufferDelay === "number" ? report.jitterBufferDelay : 0;
              var jbCount = typeof report.jitterBufferEmittedCount === "number" ? report.jitterBufferEmittedCount : 0;
              setText(statFrames, decoded);
              if (lastStatsTimeMs > 0 && nowMs > lastStatsTimeMs && decoded >= lastFramesDecoded) {
                var fps = ((decoded - lastFramesDecoded) * 1000) / (nowMs - lastStatsTimeMs);
                var label = fps.toFixed(1);
                if (jbCount > lastJitterCount && jbDelay >= lastJitterDelay) {
                  var jbMs = ((jbDelay - lastJitterDelay) / (jbCount - lastJitterCount)) * 1000;
                  label += " (jb " + jbMs.toFixed(0) + "ms)";
                }
                setText(statFps, label);
              }
              lastFramesDecoded = decoded;
              lastStatsTimeMs = nowMs;
              lastJitterDelay = jbDelay;
              lastJitterCount = jbCount;
            }
          });
        }).catch(function () {});
      }
    }, 500);
  }

  function ensurePeerConnection() {
    if (pc) {
      return pc;
    }
    remoteStream = new MediaStream();
    video.srcObject = remoteStream;

    pc = new RTCPeerConnection({ iceServers: [] });

    pc.onicecandidate = function (event) {
      if (event.candidate && event.candidate.candidate) {
        sendJson({
          type: "candidate",
          candidate: event.candidate.candidate,
          mid: event.candidate.sdpMid || "0"
        });
      }
    };

    pc.oniceconnectionstatechange = function () {
      if (pc) {
        setText(statIce, pc.iceConnectionState);
      }
    };

    pc.onconnectionstatechange = function () {
      if (pc) {
        setText(statConn, pc.connectionState);
      }
    };

    pc.ontrack = function (event) {
      if (event.receiver) {
        try {
          if ("playoutDelayHint" in event.receiver) {
            event.receiver.playoutDelayHint = 0;
          }
          if ("jitterBufferTarget" in event.receiver) {
            event.receiver.jitterBufferTarget = 0;
          }
        } catch (e) {}
      }
      if (event.streams && event.streams.length > 0) {
        var streamTracks = event.streams[0].getTracks();
        for (var i = 0; i < streamTracks.length; i++) {
          if (remoteStream.getTracks().indexOf(streamTracks[i]) === -1) {
            remoteStream.addTrack(streamTracks[i]);
          }
        }
      } else if (event.track) {
        remoteStream.addTrack(event.track);
      }
      tryPlayVideo();
    };

    // Reserved v2 input DataChannel hook (no input injection yet).
    pc.ondatachannel = function (event) {
      if (event.channel && event.channel.label === "llgss-input") {
        event.channel.onopen = function () {};
        event.channel.onmessage = function () {};
      }
    };

    startStatsPolling();
    return pc;
  }

  function handleOffer(sdp) {
    cleanupPeer();
    var peer = ensurePeerConnection();
    peer.setRemoteDescription({ type: "offer", sdp: sdp }).then(function () {
      return peer.createAnswer();
    }).then(function (answer) {
      negotiatedProfile = extractH264Profile(answer.sdp);
      setText(statProfile, negotiatedProfile);
      return peer.setLocalDescription(answer);
    }).then(function () {
      if (peer.localDescription && peer.localDescription.sdp) {
        sendJson({
          type: "answer",
          sdp: peer.localDescription.sdp
        });
      }
    }).catch(function () {
      setText(statConn, "offer-error");
    });
  }

  function scheduleReconnect() {
    if (destroyed || reconnectTimer) {
      return;
    }
    var delay = reconnectDelayMs;
    reconnectDelayMs = Math.min(reconnectDelayMs * 2, maxReconnectDelayMs);
    reconnectTimer = setTimeout(function () {
      reconnectTimer = null;
      connect();
    }, delay);
  }

  function connect() {
    if (destroyed) {
      return;
    }
    var proto = window.location.protocol === "https:" ? "wss:" : "ws:";
    var url = proto + "//" + window.location.host + "/ws";
    setText(statWs, "connecting");

    try {
      ws = new WebSocket(url);
    } catch (e) {
      setText(statWs, "error");
      scheduleReconnect();
      return;
    }

    ws.onopen = function () {
      reconnectDelayMs = 1000;
      setText(statWs, "open");
      sendJson({
        type: "hello",
        profile: getRequestedProfile()
      });
    };

    ws.onmessage = function (event) {
      var msg = null;
      try {
        msg = JSON.parse(event.data);
      } catch (e) {
        return;
      }
      if (!msg || typeof msg.type !== "string") {
        return;
      }
      if (msg.type === "offer" && typeof msg.sdp === "string") {
        handleOffer(msg.sdp);
      } else if (msg.type === "candidate" && typeof msg.candidate === "string" && pc) {
        pc.addIceCandidate({
          candidate: msg.candidate,
          sdpMid: typeof msg.mid === "string" ? msg.mid : "0"
        }).catch(function () {});
      } else if (msg.type === "error") {
        setText(statWs, "err: " + (msg.message || "unknown"));
      }
    };

    ws.onclose = function () {
      setText(statWs, "closed");
      cleanupPeer();
      ws = null;
      scheduleReconnect();
    };

    ws.onerror = function () {
      setText(statWs, "error");
    };
  }

  toggleHudBtn.addEventListener("click", function () {
    hud.classList.toggle("hidden");
    if (hud.classList.contains("hidden")) {
      stopMetricsPolling();
    } else {
      startMetricsPolling();
    }
  });

  keyframeBtn.addEventListener("click", function () {
    sendJson({ type: "request_keyframe" });
  });

  unmuteBtn.addEventListener("click", unmuteAudio);

  window.addEventListener("keydown", function (ev) {
    if (ev.key === "m" || ev.key === "M") {
      hud.classList.toggle("hidden");
      if (hud.classList.contains("hidden")) {
        stopMetricsPolling();
      } else {
        startMetricsPolling();
      }
    } else if ((ev.key === "Enter" || ev.key === " ") && !unmuteBtn.classList.contains("hidden")) {
      unmuteAudio();
    }
  });

  window.addEventListener("beforeunload", function () {
    destroyed = true;
    stopMetricsPolling();
    if (reconnectTimer) {
      clearTimeout(reconnectTimer);
      reconnectTimer = null;
    }
    cleanupPeer();
    if (ws) {
      try {
        ws.close();
      } catch (e) {}
      ws = null;
    }
  });

  if (hud && !hud.classList.contains("hidden")) {
    startMetricsPolling();
  }
  connect();
})();
