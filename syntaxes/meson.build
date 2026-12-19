BuiltinSyntaxes = [
  'vb.fgrammar',
  'py.fgrammar',
  'lisp.fgrammar',
  'epl.fgrammar',
  'lua.fgrammar',
  'verse.fgrammar',
]

foreach SyntaxFile : BuiltinSyntaxes
  configure_file(
    input : SyntaxFile,
    output : SyntaxFile,
    copy : true,
    install : true,
    install_dir : get_option('bindir') / 'syntaxes',
  )
endforeach
