rg --files -0 ~/Sounds \
  -g '*.wav' -g '*.aif' -g '*.aiff' -g '*.flac' |
fzf --read0 \
  --preview 'exec ffplay -nodisp -autoexit -loglevel quiet {}' \
  --preview-window=down:1 \
  --header='Move: audition · Enter: select · Esc: quit'
