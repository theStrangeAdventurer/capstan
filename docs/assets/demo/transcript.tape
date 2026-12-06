# Run from the repository root after seed.sh:
#   CAPSTAN_DEMO_REPO=/tmp/capstan-demo-repo vhs docs/assets/demo/transcript.tape
# Keyless: replies come from the fixture plugin started by run.sh.
Output docs/assets/demo/transcript.mp4

Set FontFamily "CaskaydiaCove Nerd Font Mono"
Set FontSize 16
Set Width 1600
Set Height 900
Set Padding 24
Set Theme "Dracula"
Set Framerate 30
Set TypingSpeed 60ms

Set Shell "bash"
Hide
Type "sh docs/assets/demo/run.sh"
Enter
Show
Sleep 6s

Type "make a chart from build/log.json"
Sleep 400ms
Enter
Sleep 6s
