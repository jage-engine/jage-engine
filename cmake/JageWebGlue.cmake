# The linker's comments around each joined file name folders of the build host and a random temporary file: the shipped script goes without them.
file(READ "${JAGE_GLUE}" _text)
string(PREPEND _text "\n")
string(REGEX REPLACE "\n[ \t]*// (end )?include: [^\n]*" "" _text "${_text}")
string(SUBSTRING "${_text}" 1 -1 _text)
file(WRITE "${JAGE_GLUE}" "${_text}")
