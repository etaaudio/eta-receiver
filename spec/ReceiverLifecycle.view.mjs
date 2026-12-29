export const title = "ETA Receiver Stream and DAC Lifecycle";

export const state = (v) => {
  const held = v.hHold ? " (OPEN held)" : "";
  const wait = v.hPc === "WAIT_OPEN" ? " [waiting to settle]" : "";
  const poll = v.pRunning ? "DAC playing" : v.pOpen ? "DAC armed" : "DAC idle";
  return [v.hSt + wait + held, poll];
};

export const group = (v) => {
  if (v.hSt === "UNPAIRED") return "Unpaired";
  if (v.hSt === "NO_DAC") return "No DAC";
  if (v.hSt === "STREAMING") return "Streaming";
  return "Idle";
};

export const colors = {
  Unpaired: "tan",
  "No DAC": "orange",
  Idle: "blue",
  Streaming: "teal",
};

export const step = (action, from, to) => {
  switch (action) {
    case "HelperHelloPairFirst": return "first sender pairs (HELLO)";
    case "HelperPairAdditional": return "additional sender pairs";
    case "HelperPeerMoved": return "active sender moves address";
    case "HelperOpenRepeat": return "active sender repeats OPEN";
    case "HelperOpenStart": return to.hHold ? "OPEN held while song-ahead fades" : "OPEN starts stream handoff";
    case "HelperOpenFinish": return "settled: DAC opened, stream starts";
    case "HelperOpenTimeout": return "wait_for(settled) times out: OPEN held";
    case "HelperReplayHeldOpen": return to.hPc === "WAIT_OPEN" ? "settled: replay held OPEN" : "settled: drop invalid held OPEN";
    case "HelperClose": return "active sender sends CLOSE";
    case "HelperIdleTimeout": return "T_IDLE expires (2 s silence)";
    case "HelperDacReleaseIdle": return "idle DAC released (5 s)";
    case "HelperDacLost": return "DAC unplugged or busy";
    case "HelperDacFound": return "DAC reconnected";
    case "HelperApplyOutput": return "output DAC switched";
    case "HelperUnpairOne": return "one sender unpaired";
    case "HelperUnpairAll": return "all senders unpaired";
    case "PollApplyCfg": return "poll applies new config";
    case "PollStartDac": return "poll starts DAC playback";
    case "PollDrainStop": return "poll finishes draining and stops DAC";
    case "PollPublishSnap": return "poll publishes snapshot";
    default: return action;
  }
};
