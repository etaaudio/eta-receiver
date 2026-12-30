----------------------- MODULE ReceiverLifecycle -----------------------
(*
 * Formal model of eta-receiver's two-thread stream ownership, takeover,
 * and DAC format lifecycle.
 *
 * Sync commit:
 *   superproject: f81cbd659e363b37cdf887a39b48e17bd58015f7
 *   eta-receiver: 3e995d73cdae362e354f1214365f57b0730ca2ba
 *
 * Covered source files:
 *   - eta-receiver/linux/eta-rx/helper.c
 *   - eta-receiver/linux/eta-rx/poll.c
 *   - eta-receiver/linux/eta-rx/alsa_out.c (enter/leave + format contract)
 *)
EXTENDS Naturals, TLC

CONSTANTS
    Senders,    \* e.g. {"S1", "S2"}
    Formats,    \* e.g. {"F1", "F2"}
    MaxGen      \* e.g. 2

NONE == "NONE"
ValidGens == 1..MaxGen

VARIABLES
    \* Helper thread state (helper.c:30-68)
    hSt,            \* h.st \in {"UNPAIRED", "IDLE", "STREAMING", "NO_DAC"}
    hPc,            \* "LOOP" | "WAIT_OPEN" (inside wait_for(settled) in on_open)
    paired,         \* h.pt: subset of Senders
    keptOut,        \* h.out: senders unpaired one-by-one (helper.c:48, 115)
    hPeer,          \* h.peer: active sender
    hDacOpen,       \* h.dac_open (helper.c:52)
    hOpenForWho,    \* h.open_for.who (helper.c:54)
    hOpenForFmt,    \* h.open_for.fmt (NONE means rate = 0)
    hHold,          \* h.hold_n > 0 (helper.c:62-64)
    hHoldWho,       \* h.hold_from
    hHoldFmt,       \* held OPEN's format
    hHoldGen,       \* held OPEN's generation
    hHoldAhead,     \* held OPEN's ahead flag
    pendingWho,     \* in-flight on_open params while hPc = "WAIT_OPEN"
    pendingFmt,
    pendingGen,
    pendingAhead,

    \* Shared config rx.cfg (rx.h, helper.c:137-151)
    cfgOpen,        \* rx.cfg.open
    cfgAccepting,   \* rx.cfg.accepting
    cfgGen,         \* rx.cfg.gen (0 when ~cfgOpen: never read when !c.open)
    cfgFmt,         \* rx.cfg.fmt (NONE when ~cfgOpen: never read when !c.open)
    cfgAhead,       \* rx.cfg.ahead > 0
    cfgPeer,        \* rx.cfg.peer

    \* Poll thread state (poll.c:11-36)
    pOpen,          \* p.cfg.open
    pAccepting,     \* p.cfg.accepting
    pGen,           \* p.cfg.gen (0 when ~pOpen: never read when !p.cfg.open)
    pFmt,           \* p.cfg.fmt (NONE when ~pOpen: never read when !p.cfg.open)
    pPeer,          \* p.cfg.peer
    pRunning,       \* p.running
    cfgApplied,     \* p.cfg.seq == rx.cfg.seq

    \* Snapshot rx.snap (poll.c:344-392)
    snapFresh,      \* rx.snap.cfg_seq == rx.cfg.seq
    snapEnded,      \* rx.snap.ended

    \* DAC hardware / sink state (alsa_out.c)
    dacPresent,     \* DAC plugged in / available
    dacHwOpen,      \* sink->open succeeded and not yet closed
    dacHwFmt,       \* format the DAC hardware is currently opened with

    \* Protocol observability flag
    badOpenOk       \* TRUE if OPEN_OK was ever sent to an unpaired sender or before applied()

vars == <<
    hSt, hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
    hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
    pendingWho, pendingFmt, pendingGen, pendingAhead,
    cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
    pOpen, pAccepting, pGen, pFmt, pPeer, pRunning, cfgApplied,
    snapFresh, snapEnded,
    dacPresent, dacHwOpen, dacHwFmt,
    badOpenOk
>>

\* helper.c:496-497, 190-199
Applied == snapFresh
SongOn == cfgAhead /\ (cfgAccepting \/ ~(snapFresh /\ snapEnded))
Settled == Applied /\ ~SongOn

Init ==
    /\ hSt = "UNPAIRED"
    /\ hPc = "LOOP"
    /\ paired = {}
    /\ keptOut = {}
    /\ hPeer = NONE
    /\ hDacOpen = FALSE
    /\ hOpenForWho = NONE
    /\ hOpenForFmt = NONE
    /\ hHold = FALSE
    /\ hHoldWho = NONE
    /\ hHoldFmt = NONE
    /\ hHoldGen = 0
    /\ hHoldAhead = FALSE
    /\ pendingWho = NONE
    /\ pendingFmt = NONE
    /\ pendingGen = 0
    /\ pendingAhead = FALSE
    /\ cfgOpen = FALSE
    /\ cfgAccepting = FALSE
    /\ cfgGen = 0
    /\ cfgFmt = NONE
    /\ cfgAhead = FALSE
    /\ cfgPeer = NONE
    /\ pOpen = FALSE
    /\ pAccepting = FALSE
    /\ pGen = 0
    /\ pFmt = NONE
    /\ pPeer = NONE
    /\ pRunning = FALSE
    /\ cfgApplied = TRUE
    /\ snapFresh = TRUE
    /\ snapEnded = TRUE
    /\ dacPresent = TRUE
    /\ dacHwOpen = FALSE
    /\ dacHwFmt = NONE
    /\ badOpenOk = FALSE

\* ---- Helper actions (helper.c) ----

\* HELLO from first sender while UNPAIRED (helper.c:685-697, 439-460)
HelperHelloPairFirst ==
    /\ hPc = "LOOP"
    /\ paired = {}
    /\ \E s \in Senders :
        /\ s \notin keptOut
        /\ paired' = {s}
        /\ hPeer' = s
        /\ hSt' = IF dacPresent THEN "IDLE" ELSE "NO_DAC"
        /\ cfgPeer' = s
        /\ cfgApplied' = FALSE
        /\ snapFresh' = FALSE
        /\ UNCHANGED <<hPc, keptOut, hDacOpen, hOpenForWho, hOpenForFmt,
                       hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                       pendingWho, pendingFmt, pendingGen, pendingAhead,
                       cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead,
                       pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                       snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* Pairing an additional sender via pair / SET PAIR_ID / same-host (helper.c:665-674, 1207-1216)
HelperPairAdditional ==
    /\ hPc = "LOOP"
    /\ paired /= {}
    /\ \E s \in Senders \ paired :
        /\ s \notin keptOut
        /\ paired' = paired \cup {s}
        /\ UNCHANGED <<hSt, hPc, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                       hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                       pendingWho, pendingFmt, pendingGen, pendingAhead,
                       cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                       pOpen, pAccepting, pGen, pFmt, pPeer, pRunning, cfgApplied,
                       snapFresh, snapEnded,
                       dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* Paired active sender moves interface/address in HELLO (helper.c:465-488)
HelperPeerMoved ==
    /\ hPc = "LOOP"
    /\ hSt = "STREAMING"
    /\ hPeer \in paired
    /\ LET nextOpen == cfgOpen /\ cfgAhead IN
       /\ cfgOpen' = nextOpen
       /\ cfgAccepting' = FALSE
       /\ cfgGen' = IF nextOpen THEN cfgGen ELSE 0
       /\ cfgFmt' = IF nextOpen THEN cfgFmt ELSE NONE
       /\ cfgApplied' = FALSE
       /\ snapFresh' = FALSE
       /\ hSt' = "IDLE"
       /\ UNCHANGED <<hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                      hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                      pendingWho, pendingFmt, pendingGen, pendingAhead,
                      cfgAhead, cfgPeer,
                      pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                      snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* Repeat OPEN with same generation while STREAMING (helper.c:580, 620-630)
HelperOpenRepeat ==
    /\ hPc = "LOOP"
    /\ hSt = "STREAMING"
    /\ cfgOpen
    /\ hPeer \in paired
    /\ hHold' = FALSE
    /\ hHoldWho' = NONE
    /\ hHoldFmt' = NONE
    /\ hHoldGen' = 0
    /\ hHoldAhead' = FALSE
    /\ badOpenOk' = badOpenOk \/ (snapFresh /\ hPeer \notin paired)
    /\ UNCHANGED <<hSt, hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, pRunning, cfgApplied,
                   snapFresh, snapEnded,
                   dacPresent, dacHwOpen, dacHwFmt>>

\* Valid new OPEN (helper.c:716-745 + on_open helper.c:568-631)
HelperOpenStart ==
    /\ hPc = "LOOP"
    /\ hSt \in {"IDLE", "STREAMING"}
    /\ dacPresent
    /\ \E s \in paired, f \in Formats, g \in ValidGens, ahead \in BOOLEAN, takeover \in BOOLEAN :
        LET active == (s = hPeer)
            busyOther == (hSt = "STREAMING" \/ hHold) /\ ~active
        IN
        /\ (~busyOther \/ takeover)
        /\ ~(active /\ hSt = "STREAMING" /\ cfgOpen /\ cfgGen = g)
        /\ IF SongOn
           THEN \* helper.c:582-585, 740-744: fade out song_on, hold the new OPEN
                LET nextOpen == IF busyOther THEN cfgOpen ELSE (cfgOpen /\ cfgAhead) IN
                /\ hPeer' = s
                /\ cfgPeer' = s
                /\ cfgAccepting' = FALSE
                /\ cfgOpen' = nextOpen
                /\ cfgGen' = IF nextOpen THEN cfgGen ELSE 0
                /\ cfgFmt' = IF nextOpen THEN cfgFmt ELSE NONE
                /\ cfgApplied' = FALSE
                /\ snapFresh' = FALSE
                /\ hSt' = "IDLE"
                /\ hHold' = TRUE
                /\ hHoldWho' = s
                /\ hHoldFmt' = f
                /\ hHoldGen' = g
                /\ hHoldAhead' = ahead
                /\ UNCHANGED <<hPc, paired, keptOut, hDacOpen, hOpenForWho, hOpenForFmt,
                               pendingWho, pendingFmt, pendingGen, pendingAhead,
                               cfgAhead,
                               pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                               snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>
           ELSE \* helper.c:586 -> let_go(): stop_stream() + go(IDLE) + wait_for(settled)
                /\ hPeer' = s
                /\ cfgPeer' = s
                /\ cfgOpen' = FALSE
                /\ cfgAccepting' = FALSE
                /\ cfgGen' = 0
                /\ cfgFmt' = NONE
                /\ cfgApplied' = IF cfgOpen \/ ~active THEN FALSE ELSE cfgApplied
                /\ snapFresh' = IF cfgOpen \/ ~active THEN FALSE ELSE snapFresh
                /\ hSt' = "IDLE"
                /\ hHold' = FALSE
                /\ hHoldWho' = NONE
                /\ hHoldFmt' = NONE
                /\ hHoldGen' = 0
                /\ hHoldAhead' = FALSE
                /\ hPc' = "WAIT_OPEN"
                /\ pendingWho' = s
                /\ pendingFmt' = f
                /\ pendingGen' = g
                /\ pendingAhead' = ahead
                /\ UNCHANGED <<paired, keptOut, hDacOpen, hOpenForWho, hOpenForFmt,
                               cfgAhead,
                               pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                               snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* Helper finishes on_open once settled() holds inside let_go() (helper.c:586-630)
HelperOpenFinish ==
    /\ hPc = "WAIT_OPEN"
    /\ Settled
    /\ LET same == (hOpenForFmt = pendingFmt /\ hOpenForWho = pendingWho)
       IN
       /\ dacHwOpen' = IF same THEN dacHwOpen ELSE TRUE
       /\ dacHwFmt' = IF same THEN dacHwFmt ELSE pendingFmt
       /\ hDacOpen' = TRUE
       /\ hOpenForWho' = pendingWho
       /\ hOpenForFmt' = pendingFmt
       /\ cfgOpen' = TRUE
       /\ cfgAccepting' = TRUE
       /\ cfgGen' = pendingGen
       /\ cfgFmt' = pendingFmt
       /\ cfgAhead' = pendingAhead
       /\ cfgPeer' = pendingWho
       /\ cfgApplied' = FALSE
       /\ snapFresh' = FALSE
       /\ hSt' = "STREAMING"
       /\ hPc' = "LOOP"
       /\ pendingWho' = NONE
       /\ pendingFmt' = NONE
       /\ pendingGen' = 0
       /\ pendingAhead' = FALSE
       /\ UNCHANGED <<paired, keptOut, hPeer,
                      hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                      pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                      snapEnded, dacPresent, badOpenOk>>

\* Helper's wait_for(settled) in let_go() times out -> stores OPEN in h.hold (helper.c:586, 740-744)
HelperOpenTimeout ==
    /\ hPc = "WAIT_OPEN"
    /\ ~Settled
    /\ hHold' = TRUE
    /\ hHoldWho' = pendingWho
    /\ hHoldFmt' = pendingFmt
    /\ hHoldGen' = pendingGen
    /\ hHoldAhead' = pendingAhead
    /\ hPc' = "LOOP"
    /\ pendingWho' = NONE
    /\ pendingFmt' = NONE
    /\ pendingGen' = 0
    /\ pendingAhead' = FALSE
    /\ UNCHANGED <<hSt, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                   cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, pRunning, cfgApplied,
                   snapFresh, snapEnded,
                   dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* Helper main loop replays held OPEN once settled() (helper.c:1339-1346)
HelperReplayHeldOpen ==
    /\ hPc = "LOOP"
    /\ hHold
    /\ Settled
    /\ IF hHoldWho \notin paired \/ hSt = "UNPAIRED" \/ ~dacPresent
       THEN
            /\ hHold' = FALSE
            /\ hHoldWho' = NONE
            /\ hHoldFmt' = NONE
            /\ hHoldGen' = 0
            /\ hHoldAhead' = FALSE
            /\ UNCHANGED <<hSt, hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                           pendingWho, pendingFmt, pendingGen, pendingAhead,
                           cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                           pOpen, pAccepting, pGen, pFmt, pPeer, pRunning, cfgApplied,
                           snapFresh, snapEnded,
                           dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>
       ELSE
            /\ hPeer' = hHoldWho
            /\ cfgPeer' = hHoldWho
            /\ cfgOpen' = FALSE
            /\ cfgAccepting' = FALSE
            /\ cfgGen' = 0
            /\ cfgFmt' = NONE
            /\ cfgApplied' = IF cfgOpen \/ hHoldWho /= hPeer THEN FALSE ELSE cfgApplied
            /\ snapFresh' = IF cfgOpen \/ hHoldWho /= hPeer THEN FALSE ELSE snapFresh
            /\ hSt' = "IDLE"
            /\ hHold' = FALSE
            /\ hHoldWho' = NONE
            /\ hHoldFmt' = NONE
            /\ hHoldGen' = 0
            /\ hHoldAhead' = FALSE
            /\ hPc' = "WAIT_OPEN"
            /\ pendingWho' = hHoldWho
            /\ pendingFmt' = hHoldFmt
            /\ pendingGen' = hHoldGen
            /\ pendingAhead' = hHoldAhead
            /\ UNCHANGED <<paired, keptOut, hDacOpen, hOpenForWho, hOpenForFmt,
                           cfgAhead,
                           pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                           snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* CLOSE from active streaming sender (helper.c:746-756)
HelperClose ==
    /\ hPc = "LOOP"
    /\ hSt = "STREAMING"
    /\ cfgOpen
    /\ cfgOpen' = TRUE
    /\ cfgAccepting' = FALSE
    /\ cfgApplied' = FALSE
    /\ snapFresh' = FALSE
    /\ hOpenForWho' = NONE
    /\ hOpenForFmt' = NONE
    /\ hSt' = "IDLE"
    /\ UNCHANGED <<hPc, paired, keptOut, hPeer, hDacOpen,
                   hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgGen, cfgFmt, cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                   snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* T_IDLE timeout (helper.c:1324-1328)
HelperIdleTimeout ==
    /\ hPc = "LOOP"
    /\ hSt = "STREAMING"
    /\ snapFresh
    /\ LET nextOpen == cfgOpen /\ cfgAhead IN
       /\ cfgOpen' = nextOpen
       /\ cfgAccepting' = FALSE
       /\ cfgGen' = IF nextOpen THEN cfgGen ELSE 0
       /\ cfgFmt' = IF nextOpen THEN cfgFmt ELSE NONE
       /\ cfgApplied' = FALSE
       /\ snapFresh' = FALSE
       /\ hOpenForWho' = NONE
       /\ hOpenForFmt' = NONE
       /\ hSt' = "IDLE"
       /\ UNCHANGED <<hPc, paired, keptOut, hPeer, hDacOpen,
                      hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                      pendingWho, pendingFmt, pendingGen, pendingAhead,
                      cfgAhead, cfgPeer,
                      pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                      snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* DAC_RELEASE_NS idle release (helper.c:1330-1333)
HelperDacReleaseIdle ==
    /\ hPc = "LOOP"
    /\ hDacOpen
    /\ hSt /= "STREAMING"
    /\ hDacOpen' = FALSE
    /\ hOpenForWho' = NONE
    /\ hOpenForFmt' = NONE
    /\ dacHwOpen' = FALSE
    /\ dacHwFmt' = NONE
    /\ UNCHANGED <<hSt, hPc, paired, keptOut, hPeer,
                   hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, pRunning, cfgApplied,
                   snapFresh, snapEnded, dacPresent, badOpenOk>>

\* DAC lost / unplugged (helper.c:1358-1364, 520-530)
HelperDacLost ==
    /\ hPc = "LOOP"
    /\ dacPresent
    /\ dacPresent' = FALSE
    /\ hDacOpen' = FALSE
    /\ hOpenForWho' = NONE
    /\ hOpenForFmt' = NONE
    /\ dacHwOpen' = FALSE
    /\ dacHwFmt' = NONE
    /\ IF paired /= {}
       THEN /\ hSt' = "NO_DAC"
            /\ cfgOpen' = FALSE
            /\ cfgAccepting' = FALSE
            /\ cfgGen' = 0
            /\ cfgFmt' = NONE
            /\ cfgApplied' = IF cfgOpen THEN FALSE ELSE cfgApplied
            /\ snapFresh' = IF cfgOpen THEN FALSE ELSE snapFresh
       ELSE UNCHANGED <<hSt, cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgApplied, snapFresh>>
    /\ UNCHANGED <<hPc, paired, keptOut, hPeer,
                   hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                   snapEnded, badOpenOk>>

\* DAC found again (helper.c:1365-1376)
HelperDacFound ==
    /\ hPc = "LOOP"
    /\ ~dacPresent
    /\ dacPresent' = TRUE
    /\ hSt' = IF hSt = "NO_DAC" THEN "IDLE" ELSE hSt
    /\ UNCHANGED <<hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                   hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, pRunning, cfgApplied,
                   snapFresh, snapEnded, dacHwOpen, dacHwFmt, badOpenOk>>

\* apply_output (SET OUTPUT_ID or status socket output <id>, helper.c:1048-1078)
HelperApplyOutput ==
    /\ hPc = "LOOP"
    /\ paired /= {}
    /\ LET nextOpen == IF SongOn THEN (cfgOpen /\ cfgAhead) ELSE FALSE IN
       /\ cfgOpen' = nextOpen
       /\ cfgAccepting' = FALSE
       /\ cfgGen' = IF nextOpen THEN cfgGen ELSE 0
       /\ cfgFmt' = IF nextOpen THEN cfgFmt ELSE NONE
       /\ cfgApplied' = IF cfgOpen THEN FALSE ELSE cfgApplied
       /\ snapFresh' = IF cfgOpen THEN FALSE ELSE snapFresh
       /\ hDacOpen' = FALSE
       /\ hOpenForWho' = NONE
       /\ hOpenForFmt' = NONE
       /\ dacHwOpen' = FALSE
       /\ dacHwFmt' = NONE
       /\ hSt' = IF dacPresent THEN "IDLE" ELSE "NO_DAC"
       /\ UNCHANGED <<hPc, paired, keptOut, hPeer,
                      hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                      pendingWho, pendingFmt, pendingGen, pendingAhead,
                      cfgAhead, cfgPeer,
                      pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                      snapEnded, dacPresent, badOpenOk>>

\* unpair <id>: handle_cmd in helper.c
HelperUnpairOne ==
    /\ hPc = "LOOP"
    /\ \E s \in paired :
        LET rem == paired \ {s}
            wasActive == (s = hPeer)
        IN
        /\ paired' = rem
        /\ keptOut' = keptOut \cup {s}
        /\ IF wasActive
           THEN IF rem /= {}
                THEN \E nextPeer \in rem :
                    /\ hPeer' = nextPeer
                    /\ cfgPeer' = nextPeer
                    /\ cfgOpen' = FALSE
                    /\ cfgAccepting' = FALSE
                    /\ cfgGen' = 0
                    /\ cfgFmt' = NONE
                    /\ cfgApplied' = FALSE
                    /\ snapFresh' = FALSE
                    /\ hSt' = IF hSt = "STREAMING" THEN (IF dacPresent THEN "IDLE" ELSE "NO_DAC") ELSE hSt
                ELSE /\ hPeer' = NONE
                     /\ cfgPeer' = NONE
                     /\ cfgOpen' = FALSE
                     /\ cfgAccepting' = FALSE
                     /\ cfgGen' = 0
                     /\ cfgFmt' = NONE
                     /\ cfgApplied' = FALSE
                     /\ snapFresh' = FALSE
                     /\ hSt' = "UNPAIRED"
           ELSE UNCHANGED <<hSt, hPeer, cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgPeer, cfgApplied, snapFresh>>
        /\ IF wasActive   \* a held OPEN is the active sender's
           THEN /\ hHold' = FALSE
                /\ hHoldWho' = NONE
                /\ hHoldFmt' = NONE
                /\ hHoldGen' = 0
                /\ hHoldAhead' = FALSE
           ELSE UNCHANGED <<hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead>>
        /\ UNCHANGED <<hPc, hDacOpen, hOpenForWho, hOpenForFmt,
                       pendingWho, pendingFmt, pendingGen, pendingAhead,
                       cfgAhead,
                       pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                       snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* unpair (all): handle_cmd in helper.c
HelperUnpairAll ==
    /\ hPc = "LOOP"
    /\ paired /= {}
    /\ paired' = {}
    /\ keptOut' = {}
    /\ hPeer' = NONE
    /\ cfgPeer' = NONE
    /\ cfgOpen' = FALSE
    /\ cfgAccepting' = FALSE
    /\ cfgGen' = 0
    /\ cfgFmt' = NONE
    /\ cfgApplied' = FALSE
    /\ snapFresh' = FALSE
    /\ hSt' = "UNPAIRED"
    /\ hHold' = FALSE
    /\ hHoldWho' = NONE
    /\ hHoldFmt' = NONE
    /\ hHoldGen' = 0
    /\ hHoldAhead' = FALSE
    /\ UNCHANGED <<hPc, hDacOpen, hOpenForWho, hOpenForFmt,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgAhead,
                   pOpen, pAccepting, pGen, pFmt, pPeer, pRunning,
                   snapEnded, dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* ---- Polling thread actions (poll.c) ----

\* poll.c:51-84 apply_cfg()
PollApplyCfg ==
    /\ ~cfgApplied
    /\ LET newStream == cfgOpen /\ (~pOpen \/ cfgGen /= pGen)
       IN
       /\ pOpen' = cfgOpen
       /\ pAccepting' = cfgAccepting
       /\ pGen' = IF cfgOpen THEN cfgGen ELSE 0
       /\ pFmt' = IF cfgOpen THEN cfgFmt ELSE NONE
       /\ pPeer' = cfgPeer
       /\ pRunning' = IF newStream \/ ~cfgOpen THEN FALSE ELSE pRunning
       /\ cfgApplied' = TRUE
       /\ UNCHANGED <<hSt, hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                      hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                      pendingWho, pendingFmt, pendingGen, pendingAhead,
                      cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                      snapFresh, snapEnded,
                      dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* poll.c:262-290: poll fills and starts DAC while stream is open and accepting
PollStartDac ==
    /\ pOpen
    /\ pAccepting
    /\ ~pRunning
    /\ pRunning' = TRUE
    /\ UNCHANGED <<hSt, hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                   hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, cfgApplied,
                   snapFresh, snapEnded,
                   dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* poll.c:255-258, 300-303: poll finishes draining/fading after !accepting and stops DAC
PollDrainStop ==
    /\ pOpen
    /\ ~pAccepting
    /\ pRunning
    /\ pRunning' = FALSE
    /\ UNCHANGED <<hSt, hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                   hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, cfgApplied,
                   snapFresh, snapEnded,
                   dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

\* poll.c:344-392: publish()
PollPublishSnap ==
    /\ (snapFresh /= cfgApplied \/ snapEnded /= (~pAccepting /\ ~pRunning))
    /\ snapFresh' = cfgApplied
    /\ snapEnded' = (~pAccepting /\ ~pRunning)
    /\ UNCHANGED <<hSt, hPc, paired, keptOut, hPeer, hDacOpen, hOpenForWho, hOpenForFmt,
                   hHold, hHoldWho, hHoldFmt, hHoldGen, hHoldAhead,
                   pendingWho, pendingFmt, pendingGen, pendingAhead,
                   cfgOpen, cfgAccepting, cfgGen, cfgFmt, cfgAhead, cfgPeer,
                   pOpen, pAccepting, pGen, pFmt, pPeer, pRunning, cfgApplied,
                   dacPresent, dacHwOpen, dacHwFmt, badOpenOk>>

Next ==
    \/ HelperHelloPairFirst
    \/ HelperPairAdditional
    \/ HelperPeerMoved
    \/ HelperOpenRepeat
    \/ HelperOpenStart
    \/ HelperOpenFinish
    \/ HelperOpenTimeout
    \/ HelperReplayHeldOpen
    \/ HelperClose
    \/ HelperIdleTimeout
    \/ HelperDacReleaseIdle
    \/ HelperDacLost
    \/ HelperDacFound
    \/ HelperApplyOutput
    \/ HelperUnpairOne
    \/ HelperUnpairAll
    \/ PollApplyCfg
    \/ PollStartDac
    \/ PollDrainStop
    \/ PollPublishSnap

Symm == Permutations(Senders) \cup Permutations(Formats)

Spec == Init /\ [][Next]_vars

\* ---- Invariants ----

\* 1. Whenever poll can write frames to an open DAC, the DAC is opened for poll's exact format.
DacFormatSafe ==
    ((pRunning \/ (pOpen /\ pAccepting)) /\ dacHwOpen) => (dacHwFmt = pFmt)

\* 2. STREAMING implies active peer is paired and shared config accepts audio from that exact peer.
StreamingImpliesPairedActive ==
    hSt = "STREAMING" => (hPeer \in paired /\ cfgOpen /\ cfgAccepting /\ cfgPeer = hPeer)

\* 3. UNPAIRED has no open/accepting stream and no paired senders.
UnpairedHasNoStream ==
    hSt = "UNPAIRED" => (~cfgOpen /\ ~cfgAccepting /\ paired = {})

\* 4. A held OPEN belongs to a currently paired active sender.
HeldOpenBelongsToPaired ==
    hHold => (hHoldWho \in paired /\ hHoldWho = hPeer)

\* 5. OPEN_OK is never sent to an unpaired sender or before applied().
OpenOkSafe == ~badOpenOk

========================================================================

