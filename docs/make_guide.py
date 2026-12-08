"""Builds FourMachineDemoGuide.pdf.

Run from the project folder: uv run --with reportlab python docs/make_guide.py
"""
from reportlab.lib import colors
from reportlab.lib.pagesizes import letter
from reportlab.lib.styles import ParagraphStyle
from reportlab.lib.units import inch
from reportlab.platypus import (PageBreak, Paragraph, Preformatted,
                                SimpleDocTemplate, Spacer, Table, TableStyle)

BLUE = colors.HexColor("#1f5fae")
GREY = colors.HexColor("#f2f4f7")
LINE = colors.HexColor("#c3c8cf")
WIDTH = letter[0] - 1.7 * inch

body = ParagraphStyle("body", fontName="Helvetica", fontSize=10, leading=14, spaceAfter=6)
cell = ParagraphStyle("cell", parent=body, fontSize=9, leading=12, spaceAfter=0)
head = ParagraphStyle("head", parent=cell, fontName="Helvetica-Bold")
title = ParagraphStyle("title", parent=body, fontName="Helvetica-Bold", fontSize=22, leading=27)
h1 = ParagraphStyle("h1", parent=body, fontName="Helvetica-Bold", fontSize=14, leading=18,
                    textColor=BLUE, spaceBefore=10, spaceAfter=5, keepWithNext=1)
h2 = ParagraphStyle("h2", parent=body, fontName="Helvetica-Bold", fontSize=10.5,
                    spaceBefore=5, spaceAfter=3, keepWithNext=1)
code = ParagraphStyle("code", fontName="Courier", fontSize=8.4, leading=11.5)

story = []


def add(*items):
    story.extend(items)


def p(text):
    add(Paragraph(text, body))


def H1(text):
    add(Paragraph(text, h1))


def H2(text):
    add(Paragraph(text, h2))


def c(text):
    return f'<font face="Courier" size="8.4">{text}</font>'


def box(flowable, fill, border):
    t = Table([[flowable]], colWidths=[WIDTH])
    t.setStyle(TableStyle([("BACKGROUND", (0, 0), (-1, -1), fill),
                           ("BOX", (0, 0), (-1, -1), 0.5, border),
                           ("LEFTPADDING", (0, 0), (-1, -1), 8),
                           ("TOPPADDING", (0, 0), (-1, -1), 5),
                           ("BOTTOMPADDING", (0, 0), (-1, -1), 6)]))
    add(t, Spacer(1, 7))


def block(text):
    box(Preformatted(text.strip("\n"), code), GREY, LINE)


def note(text):
    box(Paragraph(text, cell), colors.HexColor("#fdf3d8"), colors.HexColor("#dba520"))


def table(rows, widths):
    data = [[Paragraph(x, head if i == 0 else cell) for x in row] for i, row in enumerate(rows)]
    t = Table(data, colWidths=[w * WIDTH for w in widths], repeatRows=1)
    t.setStyle(TableStyle([("GRID", (0, 0), (-1, -1), 0.5, LINE),
                           ("BACKGROUND", (0, 0), (-1, 0), GREY),
                           ("VALIGN", (0, 0), (-1, -1), "TOP"),
                           ("TOPPADDING", (0, 0), (-1, -1), 4),
                           ("BOTTOMPADDING", (0, 0), (-1, -1), 5)]))
    add(t, Spacer(1, 8))


add(Paragraph("Four-Machine Demo Guide", title))
p("CS4390 P2P file sharing project: one tracker and three peers, each on its own machine, "
  "with commands typed live. The main setup uses four UTD CS Linux servers, all controlled from one laptop. "
  "<b>Final demo: Wednesday, Dec 9, in class (ECSS 2.415). The TA arrives at about 6:45 PM, and groups go first come, first served.</b>")
table([
    ["Window", "Server", "Role", "Starts with", "Command (tracker first)"],
    ["1", "csa-linux01", "Tracker, port 3490", "no files", c("bash run_live_demo.sh tracker")],
    ["2", "csa-linux02", "Peer1, port 5001", "notes_small.txt (50 KB)", c("bash run_live_demo.sh peer 1 &lt;T_IP&gt;")],
    ["3", "csa-linux04 or laptop", "Peer2, port 5002", "video_large.bin (4.5 MB)", c("bash run_live_demo.sh peer 2 &lt;T_IP&gt;")],
    ["4", "csa-linux03", "Peer3, port 5003", "photo_medium.bin (1 MB)", c("bash run_live_demo.sh peer 3 &lt;T_IP&gt;")],
], [.1, .14, .16, .2, .4])
p("<b>&lt;T_IP&gt;</b> is the tracker machine's address, which the tracker prints when it starts. Use the same "
  "value on every peer. Any four different CS servers will do; the numbers above are examples.")
note("<b>Four different machines are required.</b> Two windows logged in to the same server count as one "
     "machine. Do not use " + c("make demo") + " in class: it runs 13 peers on one or two machines.")
p("One role can run on your laptop instead of a server, as long as the servers can reach it (section 7). "
  "To use four laptops instead of the servers, do section 7 on each one, then continue from section 3.")

H1("1. Before demo day: get the code onto the servers")
p("Log in to one server (off campus, connect to the UTD VPN first) and run:")
block("""
cd ~
git clone https://github.com/Nattylite04/TEMP.git ProjectComplete
cd ProjectComplete
make
""")
p("Log in to the other servers and run " + c("ls ~/ProjectComplete") + ". If the folder is there, the servers share "
  "your home folder and you are done. If not, repeat the commands on each server.")
H2("If the folder is already there: update it")
block("""
cd ~/ProjectComplete
git checkout -- 'peer[4-9]/*' 'peer1[0-3]/*'
git pull
rm -rf peer[4-9] peer1[0-3]
make
""")
p("The second and fourth lines remove old peer folders that can block the pull. If they say \"did not match\" "
  "or \"No match\", the folders are already gone; carry on. To check that every machine has the same version, run "
  + c("git log --oneline -1") + " on each and compare.")

add(PageBreak())
H1("2. Open four windows")
p("On the laptop, press the Windows key, type " + c("cmd") + ", press Enter, and repeat until four windows are open. "
  "Log in to a <b>different</b> server in each, with your NetID and password:")
block("""
ssh <netid>@csa-linux01.utdallas.edu      (window 1, tracker)
ssh <netid>@csa-linux02.utdallas.edu      (window 2, Peer1)
ssh <netid>@csa-linux04.utdallas.edu      (window 3, Peer2)
ssh <netid>@csa-linux03.utdallas.edu      (window 4, Peer3)
""")
p("The prompt shows the server name; check that all four differ. If a server does not answer, try another number. "
  "Put one window in each corner of the screen (Windows key + arrow keys).")

H1("3. Start and check")
p("Do this for every practice run, and again in class before your turn. First run "
  + c("cd ~/ProjectComplete") + " in every window.")
table([
    ["Step", "Where", "What to do"],
    ["1", "Tracker", c("bash run_live_demo.sh tracker") + "<br/>Wait for \"listening on port 3490\". Note the IP it "
     "prints: that is &lt;T_IP&gt;."],
    ["2", "Each peer", c("bash run_live_demo.sh peer N &lt;T_IP&gt;") + " with N = 1, 2, 3.<br/>"
     "Wait for \"createtracker succ\" and \"PeerN: started\"."],
    ["3", "Tracker", "Type " + c("peers") + ". It must list Peer1, Peer2 and Peer3 with <b>three different IPs</b>, "
     "none of them the tracker's."],
    ["4", "Each peer's machine", "Open one more window, log in to that server, and run<br/>"
     + c("cd ~/ProjectComplete") + "<br/>" + c("bash run_live_demo.sh check &lt;T_IP&gt;")
     + "<br/>It must end with READY on all three. Then close the extra window."],
    ["5", "Every window", "Type " + c("clear") + " to start the demo with an empty screen. This only clears the text."],
], [.08, .18, .74])
p("Example of " + c("peers") + " in the tracker window:")
block("""
Peer      Address                First connected  Last request
Peer1     10.182.62.12:5001      18:40:12         18:40:12 (31 s ago)
Peer2     10.182.62.14:5002      18:40:20         18:40:20 (23 s ago)
Peer3     10.182.62.13:5003      18:40:29         18:40:29 (14 s ago)
""")
note("<b>These start commands reset the demo.</b> They delete old tracker files and old downloads of the "
     "three demo files. After practicing, stop everything (Ctrl-C) and repeat the steps, tracker first. "
     "Otherwise GET answers \"already have\" because the file was downloaded earlier.")
H2("Script or ./peer?")
p("The script writes the settings, clears old files, registers the peer's file, and then starts the same "
  + c("./tracker") + " or " + c("./peer") + ". Use the script to set up. Use " + c("./tracker") + " (in the project folder) or "
  + c("./peer") + " (inside " + c("peer1") + ", " + c("peer2") + " or " + c("peer3") + ") to restart without a reset. "
  "A peer started with " + c("./peer") + " uses the last tracker address it was given and stays silent until you type a "
  "command, so test it with " + c("REQ LIST") + ".")

add(PageBreak())
H1("4. The five minutes")
p("Arrive with section 3 done and the four windows open. Each member first explains their own part, then:")
table([
    ["Where", "Type", "What to point out"],
    ["Tracker", c("peers"),
     "Three peers on three different machines, with the time each one connected. After this, each line "
     "is one request: time, peer, command, result, and the thread that handled it."],
    ["Peer3", c("REQ LIST"), "The tracker lists three files, one from each peer."],
    ["Peer3", c("GET video_large.bin.track"),
     "The tracker file's MD5 is checked, then 4 threads fetch different segments from Peer2's address. "
     "(3/9) means segment 3 of 9. Peer2's window says \"sending\". About 20 seconds, ending in a green \"MD5 match\"."],
    ["Peer1", c("GET video_large.bin.track"),
     "Run it after Peer3 finishes. The segments come from <b>Peer3's</b> address, because the peer with "
     "the newest timestamp is chosen. A downloader has become a source."],
    ["Peer2", c("GET notes_small.txt.track"), "A quick download in the other direction."],
    ["Peer1", c("UPDATE notes_small.txt"),
     "Sends updatetracker with the byte range, IP and port filled in. It ends in \"succ\", and the tracker window "
     "shows the request."],
], [.12, .34, .54])
H2("If the TA picks the command")
table([
    ["Command", "Notes"],
    [c("REQ LIST"), "Lists the tracker's files."],
    [c("GET FILE.track"), "Gets the tracker file, then downloads FILE. Example: " + c("GET photo_medium.bin.track")],
    [c("UPDATE FILE") + " or " + c("UPDATE"),
     "Tells the tracker what this peer has of one file, or of all its files. Example: " + c("UPDATE notes_small.txt")],
    [c("updatetracker FILE START END IP PORT"),
     "The same message typed in full, with real values. Type " + c("updatetracker") + " alone to see a correct "
     "line for that peer."],
    [c("share FILE description"),
     "Sends createtracker for a file in this peer's shared folder, with the size and MD5 filled in."],
    [c("clear"), "Empties any tracker or peer window. Nothing is stopped."],
    [c("peers"), "Tracker window only. A peer connects just for the length of each request, so the tracker cannot "
     "show one leaving; its \"Last request\" time stops changing."],
], [.38, .62])
note("<b>Keep the windows safe.</b> Clicking inside a Windows command window pauses its output, and the title bar "
     "says \"Select\": press Esc. Ctrl-C stops the program, so do not use it to copy text. Closing a window, losing "
     "Wi-Fi or letting the laptop sleep ends that login and what runs in it, so plug in and turn sleep off.")

add(PageBreak())
H1("5. Use cases to practice")
p("Each one shows a feature of the project. Start from a fresh section 3 unless it says otherwise. The output is shortened, "
  "and your IPs will differ: here the tracker is 10.0.0.11, Peer1 is 10.0.0.12, Peer2 is 10.0.0.13 and Peer3 is 10.0.0.14.")

H2("A. Find and download a file")
p("<b>On Peer3:</b> " + c("REQ LIST") + ", then " + c("GET video_large.bin.track") + ". <b>Shows:</b> the tracker protocol, "
  "segments, threads and the MD5 check.")
block("""
Peer3: video_large.bin.track received, MD5 ok; 1 peer sharing this file
Peer3: video_large.bin is 4718592 bytes: 9 segments, 4 threads
Peer3: downloading 0 to 524288 bytes of video_large.bin from 10.0.0.13 5002 (1/9)
...
Peer3: File video_large.bin download complete (4718592 bytes); MD5 match a04db185...
""")
H2("B. A downloader becomes a source")
p("<b>After A, on Peer1:</b> " + c("GET video_large.bin.track") + ". <b>Shows:</b> peers share what they download. "
  "Peer1 chooses Peer3, which has the newest timestamp, and Peer3's window says so:")
block("""
Peer1: downloading 0 to 524288 bytes of video_large.bin from 10.0.0.14 5003 (1/9)
Peer3: sending video_large.bin to 10.0.0.12
""")
H2("C. A peer disappears")
p("<b>After A,</b> type " + c("quit") + " on Peer3. <b>Then on Peer1:</b> " + c("GET video_large.bin.track") + ". "
  "<b>Shows:</b> failed connections are handled. Peer1 tries Peer3, finds it gone, and gets everything from Peer2.")
block("""
Peer1: cannot connect to 10.0.0.14 5003 (peer gone); using other peers
Peer1: downloading 1048576 to 1572864 bytes of video_large.bin from 10.0.0.13 5002 (3/9)
""")
H2("D. Continue after a crash")
p("<b>On Peer3:</b> " + c("GET video_large.bin.track") + ". As soon as the first " + c("updatetracker") + " line appears, press Ctrl-C. "
  "Restart with " + c("cd ~/ProjectComplete/peer3 &amp;&amp; ./peer") + " (not the script, which would reset it). "
  "<b>Shows:</b> only the missing segments are downloaded.")
block("""
Peer3: found unfinished download video_large.bin; fetching the missing parts
Peer3: resuming video_large.bin: 4 of 9 segments already downloaded
""")
H2("E. Share a new file")
p("<b>In a second window on Peer1's machine:</b>")
block("echo hello > ~/ProjectComplete/peer1/shared/hello.txt")
p("<b>On Peer1:</b> " + c("share hello.txt Test file") + ". <b>On Peer3:</b> " + c("GET hello.txt.track") + ". "
  "<b>Shows:</b> createtracker with a file made on the spot.")
block("""
Peer1: createtracker hello.txt 6 Test_file b1946ac92492d2347c6235b4d2611184 10.0.0.12 5001
Peer1: <createtracker succ>
Peer3: File hello.txt download complete (6 bytes); MD5 match b1946ac92492d2347c6235b4d2611184
""")
p("The script does not remove this file. Afterwards, delete " + c("hello.txt") + " from the shared folders of Peer1 and Peer3.")
H2("F. Update the tracker by hand")
p("<b>On Peer1:</b> " + c("UPDATE notes_small.txt") + ". This sends the spec's " + c("updatetracker") + " message with the values "
  "filled in from what the peer really has. " + c("updatetracker") + " sends exactly what you type; enter it alone to see a "
  "correct line. "
  "<b>Shows:</b> the manual command, its reply, and the new time in " + c("peers") + ".")
block("""
Peer1: updatetracker notes_small.txt 0 51200 10.0.0.12 5001 -> succ
""")
H2("G. Mistakes get the replies the spec asks for")
table([
    ["Type", "Reply", "Meaning"],
    [c("updatetracker nofile.txt 0 100 &lt;this peer's IP&gt; &lt;port&gt;"), c("&lt;updatetracker nofile.txt ferr&gt;"), "No such tracker file"],
    [c("updatetracker FILE START END IP PORT"), c("&lt;updatetracker FILE fail&gt;"), "The values are not valid"],
    [c("share") + " a file that is already registered", c("&lt;createtracker ferr&gt;"),
     "Already exists, so the peer is added as another source instead"],
    [c("GET nofile.track"), "tracker has no nofile.track", "No such tracker file"],
    [c("GET") + " a file this peer has", "already have ...; nothing to download", "Not downloaded twice"],
], [.4, .33, .27])
H2("H. The 1024-byte limit")
p("<b>In a second window on any of the machines,</b> ask Peer1 for 2048 bytes. Type this on one line:")
block("""
bash -c 'exec 3<>/dev/tcp/<Peer1 IP>/5001; echo "<GET notes_small.txt 0 2048>" >&3; cat <&3'
""")
p("It answers " + c("&lt;GET invalid&gt;") + ", and Peer1's window says it rejected the request. <b>Shows:</b> the chunk limit is enforced.")

H2("Questions the TA may ask")
table([
    ["Question", "Short answer"],
    ["Where are the threads?", "The tracker starts one thread per request. A peer has a thread for its server, one per incoming "
     "connection, one per download with 4 workers each, and one for the periodic update."],
    ["How is a source chosen?", "For each segment, the peer that has it with the newest timestamp. If it cannot be reached, the next one is tried."],
    ["What does updatetracker do?", "It tells the tracker which bytes a peer has. Peers send it as segments finish and every 15 minutes."],
    ["When is a peer dead?", "When it has not updated within the time limit in " + c("sconfig") + ". Its line is removed at the next updatetracker for that file."],
    ["How do you know the file is correct?", "Its MD5 is compared with the one in the tracker file. The tracker file has its own MD5 check too."],
    ["Does the file go through the tracker?", "No. The tracker only says who has what. The data goes directly between peers, in chunks of at most 1024 bytes."],
], [.3, .7])

add(PageBreak())
H1("6. If something goes wrong")
table([
    ["Symptom", "Fix"],
    ["Two peers show the same IP", "Two windows are on the same server. Stop everything, log in to a different server in one of them, "
     "and repeat section 3."],
    ["./peer starts but does not show in " + c("peers"), "It contacts the tracker only when you type a command. Type " + c("UPDATE") + "."],
    ["unknown command \"UPDATE\"", "That machine has an older version. Stop the peer, update it (section 1), and start it again."],
    ["REQ LIST shows no files, or files that are not yours", "The peer is using the wrong tracker: an extra one of yours, or another group's on a shared "
     "server. Run only one tracker, and start every peer with the script and the same &lt;T_IP&gt;."],
    ["\"Missing/invalid ... cfg\"", c("./peer") + " was started in the wrong folder. Go into " + c("peer1") + ", " + c("peer2") + " or " + c("peer3") + " first."],
    ["\"cannot reach the tracker\"", "Start the tracker first and check &lt;T_IP&gt;. If the tracker is on a laptop, check section 7."],
    ["check: \"PeerN cannot be reached\"", "Is that peer still running? If so, try another server for it (on a laptop, do 7.3). If the "
     "address shown is wrong, restart it with " + c("ADVERTISE_IP=&lt;its IP&gt;") + " in front of the command."],
    ["check: \"not registered\"", "That peer has not started, or the tracker was reset after it did. Start the peer again."],
    ["\"the tracker has a different ...\"", "Two machines used the same peer number, or a machine was swapped. Fix the "
     "number, or restart the tracker and then all peers."],
    ["\"port ... is in use\"", "An old run is still going: " + c("pkill -x tracker; pkill -x peer") + ". If the message stays, "
     "someone else on that server is using the port: move to another server."],
    ["&lt;updatetracker FILE fail&gt;", "Values are missing or are still the placeholder words. Type "
     + c("updatetracker") + " alone to see a correct line."],
    ["A peer closes mid-demo", c("cd ~/ProjectComplete/peerN &amp;&amp; ./peer") + " restarts it and continues unfinished downloads, "
     "with no reset. Stay on the same server."],
    ["The tracker closes mid-demo", c("cd ~/ProjectComplete &amp;&amp; ./tracker") + " on the same server restarts it and keeps its files. "
     "The peers can stay open. The " + c("peers") + " list starts empty; type " + c("UPDATE") + " on each peer to fill it."],
], [.34, .66])

add(PageBreak())
H1("7. Using a laptop as one of the machines")
p("Only needed if the tracker or a peer runs on a laptop instead of a CS server. In these steps, the project is in "
  + c("~/ProjectComplete") + "; use your own path if it is somewhere else.")
H2("7.1 Install and build (Ubuntu, or Ubuntu in WSL)")
block("""
sudo apt update
sudo apt install -y build-essential libssl-dev git
cd ~
git clone https://github.com/Nattylite04/TEMP.git ProjectComplete
cd ProjectComplete
make
""")
p("On Ubuntu without Windows, skip to 7.4; if its firewall is on, run " + c("sudo ufw allow 3490,5001:5003/tcp") + ".")
H2("7.2 Turn on mirrored networking (Windows 11, 22H2 or newer)")
p("In Notepad, save this as " + c("C:\\Users\\&lt;you&gt;\\.wslconfig") + ". Choose \"All files\" so it is "
  "not saved as .txt. On Windows 10, see 7.5.")
block("""
[wsl2]
networkingMode=mirrored
""")
H2("7.3 Restart WSL and open the ports (PowerShell as Administrator)")
block("""
wsl --shutdown
New-NetFirewallRule -DisplayName "CS4390 P2P" -Direction Inbound -Protocol TCP `
    -LocalPort 3490,5001-5003 -Action Allow
Set-NetFirewallHyperVVMSetting -Name '{40E0AC32-46A5-438A-A0B2-2B479E8F2E90}' `
    -DefaultInboundAction Allow
""")
H2("7.4 Check the address")
p("Run " + c("hostname -I") + " in Ubuntu. It must match the Wi-Fi IPv4 address that " + c("ipconfig") + " shows in Windows; "
  "if not, mirrored mode is off. The address can change when you join a network, so check it again on demo day.")
p("<b>With CS servers:</b> keep the laptop on the campus network. The servers cannot reach a laptop that is on a phone hotspot. "
  "<b>With four laptops and no servers:</b> CometNet may block them from each other, so join all four to one phone hotspot. "
  "iPhone hotspot addresses look like 172.20.10.3.")
H2("7.5 Windows 10 (no mirrored mode)")
p("Skip 7.2 and forward the ports into WSL instead. " + c("hostname -I") + " in Ubuntu shows &lt;WSL_IP&gt;. "
  "In PowerShell as Administrator:")
block("""
foreach ($p in 3490,5001,5002,5003) {
  netsh interface portproxy add v4tov4 listenport=$p listenaddress=0.0.0.0 `
    connectport=$p connectaddress=<WSL_IP>
}
New-NetFirewallRule -DisplayName "CS4390 P2P" -Direction Inbound -Protocol TCP `
    -LocalPort 3490,5001-5003 -Action Allow
""")
p("This laptop's address is then the Wi-Fi IPv4 address from " + c("ipconfig") + ". A peer must be told to use it: "
  + c("ADVERTISE_IP=&lt;Wi-Fi IP&gt; bash run_live_demo.sh peer N &lt;T_IP&gt;") + ". &lt;WSL_IP&gt; can change when WSL restarts; "
  "if it does, run " + c("netsh interface portproxy reset") + " and add the ports again.")
H2("7.6 After the demo: undo the Windows changes (PowerShell as Administrator)")
block("""
Remove-NetFirewallRule -DisplayName "CS4390 P2P"
Set-NetFirewallHyperVVMSetting -Name '{40E0AC32-46A5-438A-A0B2-2B479E8F2E90}' `
    -DefaultInboundAction NotConfigured
netsh interface portproxy reset      # only if you used 7.5
""")
p("Then delete the lines you added to " + c(".wslconfig") + " and run " + c("wsl --shutdown") + ".")


def footer(canvas, doc):
    canvas.setFont("Helvetica", 8)
    canvas.setFillColor(colors.grey)
    canvas.drawString(.85 * inch, .5 * inch, "CS4390 P2P project - Four-Machine Demo Guide")
    canvas.drawRightString(letter[0] - .85 * inch, .5 * inch, f"Page {doc.page}")


SimpleDocTemplate("FourMachineDemoGuide.pdf", pagesize=letter, leftMargin=.85 * inch,
                  rightMargin=.85 * inch, topMargin=.75 * inch, bottomMargin=.8 * inch,
                  title="Four-Machine Demo Guide", author="CS4390 P2P project"
                  ).build(story, onFirstPage=footer, onLaterPages=footer)
