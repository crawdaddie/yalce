" Reuse tracker tokens only in explicitly marked backtick strings.
let s:outer_syntax = get(b:, 'current_syntax', 'ylc')
unlet! b:current_syntax
syntax include @ylcTracker syntax/tracker_csv.vim
let b:current_syntax = s:outer_syntax
unlet s:outer_syntax

syntax region ylcTrackerString matchgroup=ylcFString start=/`# tracker-csv\s*$/ end=/`/ keepend contains=@ylcTracker,ylcFStringInterp
highlight default link ylcTrackerString String
