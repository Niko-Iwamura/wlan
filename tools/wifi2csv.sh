#!/usr/bin/env bash
# v8d: +колонка beacon_interval_tu (TU), +тег [P2P] в capabilities для Wi-Fi Direct (P2P IE) — обычные AP без тега
# v8c: имя файла по умолчанию YYYY-MM-DD_HH-MM-SS_WLAN.csv (время старта записи), pid-файл в /tmp по интерфейсу
# v8b: после level (RSSI скана) идут метрики сигнала связи: link/station signal, chain0/1, signal avg, beacon signal avg (только в строке assoc=1)
# wifi2csv v8 — +3 колонки (HT Information Exchange, SSID List, Channel Schedule Management)
# wifi2csv v7 — непрерывная WiFi-запись: CSV + Metadata.csv + raw .txt; FT/802.11r сохранён
# v7: +40 колонок по поправкам 802.11 (b/g/n/ac/ax/be/e/h/k/mc/u/v/w/y/z/aa)
# v6: фикс [VHT80+80] (ложно срабатывал на "neither 160 nor 80+80"),
#     теги [APSD][ShortPreamble][SpectrumMgmt] из capability-поля,
#     колонки dot11k, dot11k_neighbor_report, dot11v_bss_transition
# sudo bash wifi2csv.sh [interval_sec] [out.csv] [count]   (0 = back-to-back / непрерывно; out.csv по умолчанию = YYYY-MM-DD_HH-MM-SS_WLAN.csv)
set -u
export LC_ALL=C
HDR='time,seconds_elapsed,level,link_signal_dbm,sta_signal_dbm,sta_signal_chain0_dbm,sta_signal_chain1_dbm,sta_signal_avg_dbm,sta_beacon_signal_avg_dbm,frequency,capabilities,BSSID,SSID,channel,bw_mhz,phy,country,wps_manufacturer,wps_model,stations,chan_util_pct,last_seen_ms,beacon_interval_tu,assoc,mdid,dot11k,dot11k_neighbor_report,dot11v_bss_transition,dot11b_dsss_rates,dot11g_erp,dot11n_obss_scan,dot11n_psmp,dot11n_sec_chan_offset_ie,dot11ac_opmode_notification,dot11ac_tpe,dot11ax_twt_responder,dot11be_mlo,dot11e_wmm,dot11e_uapsd,dot11h_power_constraint,dot11h_tpc_report,dot11k_radio_measure,dot11k_ap_channel_report,dot11k_measurement_pilot,dot11mc_ftm_range,dot11u_interworking_bit,dot11u_interworking_ie,dot11u_network_type,dot11u_anqp,dot11u_qos_map,dot11v_wnm_sleep,dot11v_tfs,dot11v_tim_broadcast,dot11v_multiple_bssid,dot11v_utf8_ssid,dot11v_proxy_arp,dot11v_fms,dot11v_dms,dot11v_event,dot11v_diagnostics,dot11v_location,dot11v_wnm_notification,dot11w_bip,dot11w_psk_sha256,dot11y_ecs,dot11z_tdls_prohibited,dot11aa_scs,wpa3_sae_ext_key,dot11n_ht_info_exchange,dot11v_ssid_list,dot11ac_channel_schedule_mgmt,venue_group,venue_type'
emit_rows() {
  local raw="$1" linkraw="$2" statraw="$3" tnow="$4" abssid abw lsig ssig sc0 sc1 savg bavg
  lsig=$(printf '%s\n' "$linkraw" | awk '$1=="signal:"{print $2; exit}')
  read -r ssig sc0 sc1 savg bavg < <(printf '%s\n' "$statraw" | awk -F'\t' '
    $2 ~ /^signal: *$/ && !a { v=$3; a=1; sg=v; sub(/ .*/,"",sg); c0="-"; c1="-"
      if(match(v,/\[[^]]*\]/)){ t=substr(v,RSTART+1,RLENGTH-2); n=split(t,q,/, */); if(n>=1)c0=q[1]; if(n>=2)c1=q[2] }
      s1=sg }
    $2=="signal avg:" && !b { sa=$3; sub(/ .*/,"",sa); b=1 }
    $2=="beacon signal avg:" && !c { sb=$3; sub(/ .*/,"",sb); c=1 }
    END{ print (s1==""?"-":s1), (c0==""?"-":c0), (c1==""?"-":c1), (sa==""?"-":sa), (sb==""?"-":sb) }')
  [[ "$ssig" == "-" ]] && ssig=""; [[ "$sc0" == "-" ]] && sc0=""; [[ "$sc1" == "-" ]] && sc1=""; [[ "$savg" == "-" ]] && savg=""; [[ "$bavg" == "-" ]] && bavg=""
  abssid=$(printf '%s\n' "$linkraw" | awk '/^Connected to /{print $3}')
  abw=$(printf '%s\n' "$linkraw" | awk '/rx bitrate:/{for(i=1;i<=NF;i++) if($i ~ /MHz$/){sub(/MHz/,"",$i); print $i; exit}}')
  printf '%s\n' "$raw" | awk -v tnow="$tnow" -v t0="$T0" -v abssid="$abssid" -v abw="$abw" -v lsig="$lsig" -v ssig="$ssig" -v sc0="$sc0" -v sc1="$sc1" -v savg="$savg" -v bavg="$bavg" '
  function csvq(s){ if(s~/[",]/){gsub(/"/,"\"\"",s); s="\"" s "\""} return s }
  function akmstr(s,  n,a,i,out,t){
    n=split(s,a," "); out=""
    for(i=1;i<=n;i++){
      t=a[i]
      if(t=="FT/PSK")t="FT/PSK"
      else if(t=="FT/SAE")t="FT/SAE"
      else if(t=="FT/802.1X"||t=="FT/EAP")t="FT/EAP"
      else if(t~/PSK/)t="PSK"
      else if(t~/SAE/)t="SAE"
      else if(t~/802\.1X|EAP/)t="EAP"
      else if(t~/OWE/)t="OWE"
      if(index("+" out "+","+" t "+")==0)out=out (out?"+":"") t
    }
    return out?out:s
  }
  function strip_sae(s,  n,a,i,out){
    n=split(s,a,"+"); out=""
    for(i=1;i<=n;i++){ if(a[i]=="SAE")continue; out=out (out?"+":"") a[i] }
    return out?out:s
  }
  function cipstr(s,  n,a,i,ccmp,tkip,oth,out){
    n=split(s,a," ")
    for(i=1;i<=n;i++){
      if(a[i]~/CCMP/)ccmp=1; else if(a[i]~/TKIP/)tkip=1
      else oth=oth (oth?"+":"") a[i]
    }
    out=""
    if(ccmp)out="CCMP"
    if(tkip)out=out (out?"+":"") "TKIP"
    if(oth)out=out (out?"+":"") oth
    return out?out:"CCMP"
  }
  function chan(f){
    if(f==2484)return 14
    if(f<2500)return int((f-2407)/5)
    if(f<5925)return int((f-5000)/5)
    if(f<=7125)return int((f-5950)/5)
    return 0
  }
  function width(){
    if(vhtw==2)return 160
    if(vhtw==3)return "80+80"
    if(vhtw==1){ if(hashe && seg2>0 && seg2!=seg1)return 160; return 80 }
    if(ht40)return 40
    return 20
  }
  function phy(){
    if(haseht)return "be"; if(hashe)return "ax"; if(hasvht)return "ac"
    if(hasht)return "n"; if(freq<2500)return "g"; return "a"
  }
  function emit(  caps,akm,akm2,bw,asc,ft,m1,m2,m3,m4,m5,m6){
    if(bssid=="")return
    caps=""
    if(hw)caps=caps "[WPA-" akmstr(wa) "-" cipstr(wc) "]"
    if(hr){
      akm=akmstr(ra); akm2=akm
      if(akm~/PSK/ && akm~/SAE/)akm2=strip_sae(akm)
      caps=caps "[WPA2-" akm2 "-" cipstr(rc) "][RSN-" akm "-" cipstr(rc) "]"
    }
    if(!hw && !hr && priv)caps=caps "[WEP]"
    if(hasht)caps=caps "[HT]"
    if(hasvht)caps=caps "[VHT]"
    if(hashe)caps=caps "[HE]"
    if(haseht)caps=caps "[EHT]"
    if(vht160)caps=caps "[VHT160]"
    if(vht8080)caps=caps "[VHT80+80]"
    if(he160)caps=caps "[HE160]"
    if(mfpc)caps=caps "[MFPC]"
    if(mfpr)caps=caps "[MFPR]"
    ft=(ra~/FT\// || wa~/FT\// || mdie)
    if(ft)caps=caps "[FT]"
    caps=caps (ibss?"[IBSS]":"[ESS]")
    if(apsd)caps=caps "[APSD]"
    if(spre)caps=caps "[ShortPreamble]"
    if(smgmt)caps=caps "[SpectrumMgmt]"
    if(wps)caps=caps "[WPS]"
    if(p2p)caps=caps "[P2P]"
    bw=width(); asc=0
    m1=m2=m3=m4=m5=m6=""
    if(abssid!="" && bssid==abssid){ asc=1; if(abw+0>0)bw=abw; m1=lsig; m2=ssig; m3=sc0; m4=sc1; m5=savg; m6=bavg }
    printf "%s,%.3f,%d,%s,%s,%s,%s,%s,%s,%d,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%d,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s\n",
      tnow,(tnow-t0)/1e9,sig,m1,m2,m3,m4,m5,m6,freq,caps,bssid,csvq(ssid),chan(freq),bw,phy(),
      country,csvq(wman),csvq(wmod),stations,util,lastms,bint,asc,mdid,rmk,rmnr,bsst,
      (freq<2500 && dsssr),erp,obss,psmp,sco,opmn,tpe,twt,mlo,wmm,uapsd,pwrc,tpcr,rmeas,apcr,mpt,ftmr,
      iwbit,usec,nettype,anqp,qosmap,wnmslp,tfs,timb,mbssid,utf8,parp,fms,dms,evt,diag,loc,wnmn,
      bip,(ra~/SHA-256/),ecs,tdlsp,scs,(ra~/SAE-EXT-KEY/),htie,ssidl,csm,vgrp,vtyp
  }
  /^BSS /{
    emit()
    bssid=$2; sub(/\(.*/,"",bssid)
    freq=0; sig=0; ssid=""; priv=0; ibss=0; wps=0
    hr=0; hw=0; ra=""; rc=""; wa=""; wc=""; sect=""
    hasht=0; hasvht=0; hashe=0; haseht=0; vht160=0; vht8080=0; he160=0
    mfpc=0; mfpr=0; ht40=0; vhtw=0; seg1=0; seg2=0
    bint=""; p2p=0; country=""; wman=""; wmod=""; stations=""; util=""; lastms=""; mdie=0; mdid=""
    apsd=0; spre=0; smgmt=0; rmk=0; rmnr=0; bsst=0
    dsssr=0; erp=0; obss=0; psmp=0; sco=0; opmn=0; tpe=0; twt=0; mlo=0; wmm=0; uapsd=0; pwrc=0; tpcr=0
    rmeas=0; apcr=0; mpt=0; ftmr=0; iwbit=0; usec=0; nettype=""; anqp=0; qosmap=0; wnmslp=0; tfs=0; timb=0
    mbssid=0; utf8=0; parp=0; fms=0; dms=0; evt=0; diag=0; loc=0; wnmn=0; bip=0; ecs=0; tdlsp=0; scs=0; htie=0; ssidl=0; csm=0; vgrp=""; vtyp=""
    next
  }
  /^\t[A-Za-z0-9]/{
    line=$0; sub(/^\t/,"",line)
    sect=line; sub(/:.*/,"",sect)
    if(line~/^SSID: /)ssid=substr(line,7)
    else if(line~/^freq: /)freq=$2+0
    else if(line~/^signal: /)sig=$2+0
    else if(line~/^capability: /){
      priv=(line~/Privacy/); ibss=(line~/IBSS/)
      apsd=(line~/APSD/); spre=(line~/ShortPreamble/); smgmt=(line~/SpectrumMgmt/); rmeas=(line~/RadioMeasure/)
    }
    else if(line~/^Country: /)country=$2
    else if(line~/^beacon interval: /)bint=$3+0
    else if(line~/^last seen: / && line~/ms ago/)lastms=$3+0
    else if(line~/^Vendor specific: OUI 00:50:f2, data: 04/)wps=1
    else if(line~/^Supported rates: /){ r=substr(line,17); if(r~/(^| )(1\.0|2\.0|5\.5|11\.0)\*?( |$)/)dsssr=1 }
    if(sect=="RSN")hr=1
    if(sect=="WPA")hw=1
    if(sect=="WPS")wps=1
    if(sect=="P2P")p2p=1
    if(sect ~ /Mobility/)mdie=1
    if(sect=="HT capabilities")hasht=1
    if(sect=="VHT capabilities")hasvht=1
    if(sect=="HE capabilities")hashe=1
    if(sect=="EHT capabilities")haseht=1
    if(sect=="RM enabled capabilities")rmk=1
    if(sect=="ERP")erp=1
    if(sect=="Overlapping BSS scan params")obss=1
    if(sect=="Secondary Channel Offset")sco=1
    if(sect=="Transmit Power Envelope")tpe=1
    if(sect=="Multi-Link")mlo=1
    if(sect=="WMM")wmm=1
    if(sect=="Power constraint")pwrc=1
    if(sect=="TPC report")tpcr=1
    if(sect=="AP Channel Report")apcr=1
    if(sect=="Measurement Pilot Transmission")mpt=1
    if(sect=="802.11u Interworking")usec=1
    if(sect=="802.11u Advertisement")anqp=1
    next
  }
  /^\t\t/{
    line=$0; sub(/^\t+/,"",line); sub(/^ \* /,"",line)
    if(sect=="RSN"||sect=="WPA"){
      if(line~/^Pairwise ciphers: /){
        if(sect=="RSN")rc=substr(line,19); else wc=substr(line,19)
      }else if(line~/^Authentication suites: /){
        if(sect=="RSN")ra=substr(line,24); else wa=substr(line,24)
      }else if(sect=="RSN" && line~/^Capabilities: /){
        mfpc=(line~/MFP-capable/); mfpr=(line~/MFP-required/)
      }
    }
    if(sect=="RM enabled capabilities" && line~/^Neighbor Report/)rmnr=1
    if(sect=="Extended capabilities"){
      if(line~/^BSS Transition/)bsst=1
      if(line~/^WNM-Sleep Mode/)wnmslp=1
      if(line~/^TFS( |$)/)tfs=1
      if(line~/^TIM Broadcast/)timb=1
      if(line~/^Multiple BSSID/)mbssid=1
      if(line~/^UTF-8 SSID/)utf8=1
      if(line~/^Proxy ARP Service/)parp=1
      if(line~/^FMS( |$)/)fms=1
      if(line~/^DMS( |$)/)dms=1
      if(line~/^Event( |$)/)evt=1
      if(line~/^Diagnostics( |$)/)diag=1
      if(line~/^(Location Tracking|Civic Location|Geospatial Location)/)loc=1
      if(line~/^WNM-Notification/)wnmn=1
      if(line~/^Interworking( |$)/)iwbit=1
      if(line~/^QoS Map/)qosmap=1
      if(line~/^Extended Channel Switching/)ecs=1
      if(line~/^TDLS Prohibited/)tdlsp=1
      if(line~/^SCS( |$)/)scs=1
      if(line~/^HT Information Exchange/)htie=1
      if(line~/^SSID List/)ssidl=1
      if(line~/^Channel Schedule Management/)csm=1
      if(line~/^Operating Mode Notification/)opmn=1
      if(line~/^TWT Responder Support/)twt=1
      if(line~/^PSMP Capability/)psmp=1
    }
    if(sect=="RM enabled capabilities" && line~/^FTM Range Report/)ftmr=1
    if(sect=="RSN" && line~/^Group mgmt cipher suite: /)bip=1
    if(sect=="WMM" && line~/^u-APSD/)uapsd=1
    if(sect=="802.11u Interworking" && line~/^Network Type: /){ if(match(line,/\(.*\)/))nettype=substr(line,RSTART+1,RLENGTH-2) }
    if(sect=="802.11u Interworking" && line~/^Venue Group: /)vgrp=substr(line,14)+0
    if(sect=="802.11u Interworking" && line~/^Venue Type: /)vtyp=substr(line,13)+0
    if(line~/^Mobility Domain Identifier: /)mdid=substr(line,29)
    if(line~/^Supported Channel Width: 160/)vht160=1
    if(line~/^Supported Channel Width:.*80\+80/ && line!~/neither/)vht8080=1
    if(line~/^HE160/)he160=1
    if(line~/^secondary channel offset: (above|below)/)ht40=1
    if(line~/^channel width: /)vhtw=substr(line,16)+0
    if(line~/^center freq segment 1: /)seg1=substr(line,24)+0
    if(line~/^center freq segment 2: /)seg2=substr(line,24)+0
    if(line~/^Manufacturer: /)wman=substr(line,15)
    if(line~/^Model: /)wmod=substr(line,8)
    if(line~/^station count: /)stations=substr(line,16)
    if(line~/^channel utilisation: /){split(substr(line,22),u,"/"); util=int(u[1]*100/255+0.5)}
    next
  }
  END{emit()}
  '
}
# --from-raw IN_raw.txt OUT.csv : rebuild a CSV from a saved raw log (no root, no Wi-Fi)
if [[ "${1:-}" == --from-raw ]]; then
  [[ -r "${2:-}" && -n "${3:-}" ]] || { echo "usage: $0 --from-raw IN_raw.txt OUT.csv" >&2; exit 2; }
  D=$(mktemp -d); trap 'rm -rf "$D"' EXIT
  awk -v d="$D" '
    function done_(){ if(f){ close(f ".scan"); close(f ".link"); close(f ".stat") } }
    /^########## SCAN #/ { done_(); n++; f=d "/" n; part=".scan"; split($0,a,"time_ns="); split(a[2],t," ")
      print t[1] > (f ".t"); close(f ".t"); printf "" > (f ".scan"); printf "" > (f ".link"); printf "" > (f ".stat"); next }
    /^########## SESSION START/ { done_(); f=""; if(!t0){ split($0,a,"time_ns="); split(a[2],t," "); t0=t[1]; print t0 > (d "/t0") } next }
    f && $0=="========== link ==========" { part=".link"; next }
    f && $0=="========== station ==========" { part=".stat"; next }
    f { print > (f part) }
    END { print n+0 > (d "/n") }' "$2"
  N=$(cat "$D/n"); (( N > 0 )) || { echo "no scans in $2" >&2; exit 1; }
  T0=$(cat "$D/t0" 2>/dev/null || cat "$D/1.t")
  T0=$(( T0 / 1000000 * 1000000 ))
  printf '%s\n' "$HDR" > "$3"
  for (( i=1; i<=N; i++ )); do
    grep -q '^BSS ' "$D/$i.scan" || continue
    emit_rows "$(cat "$D/$i.scan")" "$(cat "$D/$i.link")" "$(cat "$D/$i.stat")" "$(cat "$D/$i.t")" | sort -t, -k3,3nr >> "$3"
  done
  exit 0
fi
if (( EUID != 0 )); then exec sudo bash "$0" "$@"; fi
command -v iw >/dev/null || { echo "нет iw: sudo apt install iw" >&2; exit 1; }
INTERVAL="${1:-12}"; OUT="${2:-}"; COUNT="${3:-0}"
[[ -n "${5:-}" ]] && IFACE="$5"  # the GUI passes it: pkexec drops the environment
IFACE="${IFACE:-$(iw dev | awk '$1=="Interface"{print $2; exit}')}"
[[ -n "$IFACE" ]] || { echo "Wi-Fi интерфейс не найден" >&2; exit 1; }
# pid-файл привязан к интерфейсу (имя CSV теперь каждый раз новое)
PIDF="/tmp/wifi2csv_${IFACE}.pid"
if [[ -f "$PIDF" ]] && kill -0 "$(cat "$PIDF")" 2>/dev/null; then
  echo "уже пишется pid=$(cat "$PIDF")" >&2; exit 1
fi
echo $$ > "$PIDF"
T0=$(date +%s%N)
# новая запись без явного имени -> YYYY-MM-DD_HH-MM-SS_WLAN.csv (время старта)
if [[ -z "$OUT" ]]; then
  OUT="$(date -d "@$((T0/1000000000))" +%Y-%m-%d_%H-%M-%S)_WLAN.csv"
fi
RAW="${OUT%.csv}_raw.txt"
if [[ -s "$OUT" ]]; then
  FIRST_NS=$(sed -n '2p' "$OUT" | cut -d, -f1)
  [[ "$FIRST_NS" =~ ^[0-9]+$ ]] || FIRST_NS=$T0
  T0=$(( FIRST_NS / 1000000 * 1000000 ))
  # старый CSV без колонок k/v: дописывать в него новые строки нельзя
  if [[ "$(head -n1 "$OUT")" != "$HDR" ]]; then
    echo "заголовок $OUT не совпадает с v8 (нужны колонки dot11k/dot11v) — укажите другой файл" >&2
    rm -f "$PIDF"; exit 1
  fi
else
  printf '%s\n' "$HDR" > "$OUT"
fi
START_MS=$(( T0 / 1000000 ))
META="$(dirname "$OUT")/Metadata.csv"
TZNAME=$(cat /etc/timezone 2>/dev/null || readlink -f /etc/localtime | sed 's|.*/zoneinfo/||')
REC_TIME=$(date -d "@$((START_MS/1000))" +%Y-%m-%d_%H-%M-%S)
MID=$(cat /etc/machine-id 2>/dev/null || echo unknown)
RATE_MS=$(awk -v i="$INTERVAL" 'BEGIN{printf "%d", i*1000}')
{
  printf 'version,device name,recording epoch time,recording time,recording timezone,platform,appVersion,device id,sensors,sampleRateMs,standardisation,platform version\n'
  printf '3,%s,%s,%s,%s,linux,5.0,%s,WiFi,%s,false,%s\n' \
    "$(hostname)" "$START_MS" "$REC_TIME" "$TZNAME" "$MID" "$RATE_MS" "$(uname -r)"
} > "$META"
{
  printf '########## SESSION START | time_ns=%s | local=%s | iface=%s | interval=%s | count=%s | csv=%s | raw=%s ##########\n' \
    "$T0" "$(date -d "@$((T0/1000000000))" '+%F %T')" "$IFACE" "$INTERVAL" "$COUNT" "$OUT" "$RAW"
  printf '========== iw dev ==========\n'; iw dev
  printf '========== iw list ==========\n'; iw list
} >> "$RAW"
echo "iface=$IFACE csv=$OUT raw=$RAW meta=$META interval=${INTERVAL}s count=$COUNT pid=$$" >&2
# 4th arg "stdin-stop": stop when the caller closes stdin (the GUI cannot signal a root process)
if [[ "${4:-}" == stdin-stop ]]; then
  exec 3<&0
  ( cat <&3 >/dev/null; kill -TERM $$ 2>/dev/null ) &
fi
# under pkexec, hand the files to the user who started the capture
if [[ -n "${PKEXEC_UID:-}" ]]; then chown "$PKEXEC_UID" "$OUT" "$RAW" "$META"; fi
trap 'rm -f "$PIDF"; echo "остановлено: $OUT / $RAW (сканов: $n)" >&2; exit 0' INT TERM

scan_once() {
  local sn="$1" raw tstart tnow linkraw statraw dur bssn abssid abw lsig ssig sc0 sc1 savg bavg
  tstart=$(date +%s%N)
  raw=$(iw dev "$IFACE" scan flush 2>/dev/null)
  [[ -n "$raw" ]] || raw=$(iw dev "$IFACE" scan 2>/dev/null)
  [[ -n "$raw" ]] || raw=$(iw dev "$IFACE" scan dump 2>/dev/null)
  tnow=$(date +%s%N)
  linkraw=$(iw dev "$IFACE" link 2>&1)
  statraw=$(iw dev "$IFACE" station dump 2>&1)
  dur=$(( (tnow - tstart)/1000000 ))
  bssn=$(printf '%s\n' "$raw" | grep -c '^BSS ')
  {
    printf '########## SCAN #%s | time_ns=%s | local=%s | iface=%s | scan_ms=%s | bss=%s ##########\n' \
      "$sn" "$tnow" "$(date -d "@$((tnow/1000000000))" '+%F %T')" "$IFACE" "$dur" "$bssn"
    if [[ -n "$raw" ]]; then printf '%s\n' "$raw"; else echo "[EMPTY SCAN]"; fi
    printf '========== link ==========\n%s\n' "$linkraw"
    printf '========== station ==========\n%s\n' "$statraw"
  } >> "$RAW"
  if [[ -z "$raw" ]]; then echo "пустой скан #$sn" >&2; return 1; fi
  emit_rows "$raw" "$linkraw" "$statraw" "$tnow"
}
n=0
while :; do
  rows=$(scan_once $((n+1))) || true
  if [[ -n "$rows" ]]; then
    printf '%s\n' "$rows" | sort -t, -k3,3nr >> "$OUT"
    n=$((n+1))
    echo "$(date +%T) scan#$n BSS=$(printf '%s\n' "$rows" | wc -l)" >&2
  fi
  (( COUNT > 0 && n >= COUNT )) && break
  if awk -v i="$INTERVAL" 'BEGIN{exit !(i>0)}'; then sleep "$INTERVAL" & wait $!; fi  # wait: a stop signal is handled at once
done
rm -f "$PIDF"
echo "готово -> $OUT / $RAW (сканов: $n)" >&2
