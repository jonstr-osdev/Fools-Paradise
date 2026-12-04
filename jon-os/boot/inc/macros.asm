;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;;
;;; JON-STR 03-07-2026
;;;     - Shared macros
;;;     - Debug string helpers
;;;
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%ifndef __MACROS_ASM__
%define __MACROS_ASM__


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; MAKE_DEBUG_STRING: creates a CR+LF terminated string
;;;   - usage: label: MAKE_DEBUG_STRING "message"
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%macro MAKE_DEBUG_STRING 1
    db %1, CHAR_CR, CHAR_LF, 0
%endmacro


;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;
;;; PRINT_DBG_SERIAL: prints a debug string to serial
;;;   - usage: PRINT_DBG_SERIAL label
;;;   - requires i_print_dbg_serial to be defined
;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;;

%macro PRINT_DBG_SERIAL 1
    push esi
    mov esi, %1
    call i_print_dbg_serial
    pop esi
%endmacro


%endif ; __MACROS_ASM__
