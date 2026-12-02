'use strict';

const KEYWORDS = [
  ['declare', 'Declare a foreign function'],
  ['import', 'Import a module'],
  ['from', 'Specify a module path or foreign library'],
  ['byref', 'Declare a reference parameter or pass a writable local by reference'],
  ['def', 'Declare a function or method'],
  ['var', 'Declare a variable'],
  ['export', 'Export a top-level declaration'],
  ['try', 'Run a protected block'],
  ['catch', 'Handle an Error'],
  ['throw', 'Raise an Error'],
  ['return', 'Return from a function'],
  ['if', 'Conditional statement'],
  ['else', 'Alternative branch'],
  ['while', 'Loop while a condition is true'],
  ['break', 'Exit the nearest loop'],
  ['typedef', 'Declare a compile-time type alias'],
  ['enum', 'Declare an enumeration'],
  ['is', 'Test the runtime type of a value'],
  ['class', 'Declare a class'],
  ['interface', 'Declare a method contract'],
  ['extend', 'Specify the parent class'],
  ['implement', 'List implemented interfaces'],
  ['override', 'Override an inherited instance method'],
  ['static', 'Declare a class method'],
  ['dynamic', 'Hold a value that requires an explicit cast'],
  ['as', 'Check a runtime type'],
  ['this', 'Current method receiver'],
  ['continue', 'Continue the nearest loop'],
  ['null', 'Null value'],
  ['true', 'Boolean true'],
  ['false', 'Boolean false']
];

const BUILTINS = [
  ['Error', 'Construct an Error from a message string'],
  ['array', 'Create an empty array'],
  ['ByteBuffer', 'Allocate a fixed-size, zero-filled byte buffer'],
  ['byte', 'Convert an integer in [0, 255] to an unsigned byte'],
  ['object', 'Create a new object']
];

const SNIPPETS = [
  ['class', 'class ${1:Name} {\n\t${0}\n}', 'Class declaration'],
  ['interface', 'interface ${1:Name} {\n\t${0}\n}', 'Interface declaration'],
  ['lambda', '@(${1:arg}) {\n\t${0}\n}', 'Anonymous function'],
  ['lambda0', '@{\n\t${0}\n}', 'Zero-parameter anonymous function'],
  ['def', 'def ${1:FunctionName}(${2}) {\n\t${0}\n}', 'Function declaration'],
  ['if', 'if (${1:condition}) {\n\t${0}\n}', 'If statement'],
  ['while', 'while (${1:condition}) {\n\t${0}\n}', 'While loop'],
  ['var', 'var ${1:name} = ${0:null};', 'Variable declaration'],
  ['import', 'import ${1:module};', 'Import a module']
];

module.exports = { KEYWORDS, BUILTINS, SNIPPETS };
