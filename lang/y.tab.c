/* A Bison parser, made by GNU Bison 3.8.2.  */

/* Bison implementation for Yacc-like parsers in C

   Copyright (C) 1984, 1989-1990, 2000-2015, 2018-2021 Free Software Foundation,
   Inc.

   This program is free software: you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation, either version 3 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program.  If not, see <https://www.gnu.org/licenses/>.  */

/* As a special exception, you may create a larger work that contains
   part or all of the Bison parser skeleton and distribute that work
   under terms of your choice, so long as that work isn't itself a
   parser generator using the skeleton or a modified version thereof
   as a parser skeleton.  Alternatively, if you modify or redistribute
   the parser skeleton itself, you may (at your option) remove this
   special exception, which will cause the skeleton and the resulting
   Bison output files to be licensed under the GNU General Public
   License without this special exception.

   This special exception was added by the Free Software Foundation in
   version 2.2 of Bison.  */

/* C LALR(1) parser skeleton written by Richard Stallman, by
   simplifying the original so-called "semantic" parser.  */

/* DO NOT RELY ON FEATURES THAT ARE NOT DOCUMENTED in the manual,
   especially those whose name start with YY_ or yy_.  They are
   private implementation details that can be changed or removed.  */

/* All symbols defined below should begin with yy or YY, to avoid
   infringing on user name space.  This should be done even for local
   variables, as they might otherwise be expanded by user macros.
   There are some unavoidable exceptions within include files to
   define necessary library symbols; they are noted "INFRINGES ON
   USER NAME SPACE" below.  */

/* Identify Bison output, and Bison version.  */
#define YYBISON 30802

/* Bison version string.  */
#define YYBISON_VERSION "3.8.2"

/* Skeleton name.  */
#define YYSKELETON_NAME "yacc.c"

/* Pure parsers.  */
#define YYPURE 0

/* Push parsers.  */
#define YYPUSH 0

/* Pull parsers.  */
#define YYPULL 1




/* First part of user prologue.  */
#line 1 "lang/parser.y"

#ifndef _LANG_TAB_H
#define _LANG_TAB_H
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include "parse.h"
#include "serde.h"
#include "common.h"
#include <string.h>

/* prototypes */
extern void yyerror(const char *s);

extern int yylineno;
extern int yycolumn;
extern char *yytext;

#define SET_AST_LOC(ast, loc)                                                \
  ast_set_loc((ast), (loc).first_line, (loc).first_column, (loc).last_line,  \
              (loc).last_column)

/* Keep identifier spans even when their enclosing node spans a declaration. */
#define AST_ID_LOC(value, loc)                                              \
  ({ Ast *id = ast_identifier(value); SET_AST_LOC(id, loc); id; })

#define SET_AST_PARENS(ast, loc)                                             \
  ast_set_parens((ast), (loc).first_line, (loc).first_column, (loc).last_line, \
                 (loc).last_column)

#define AST_CONST(type, val)                                            \
    ({                                                                  \
      Ast *prefix = Ast_new(type);                                      \
      prefix->data.type.value = val;                                    \
      prefix;                                                           \
    })


#line 110 "lang/y.tab.c"

# ifndef YY_CAST
#  ifdef __cplusplus
#   define YY_CAST(Type, Val) static_cast<Type> (Val)
#   define YY_REINTERPRET_CAST(Type, Val) reinterpret_cast<Type> (Val)
#  else
#   define YY_CAST(Type, Val) ((Type) (Val))
#   define YY_REINTERPRET_CAST(Type, Val) ((Type) (Val))
#  endif
# endif
# ifndef YY_NULLPTR
#  if defined __cplusplus
#   if 201103L <= __cplusplus
#    define YY_NULLPTR nullptr
#   else
#    define YY_NULLPTR 0
#   endif
#  else
#   define YY_NULLPTR ((void*)0)
#  endif
# endif

#include "y.tab.h"
/* Symbol kind.  */
enum yysymbol_kind_t
{
  YYSYMBOL_YYEMPTY = -2,
  YYSYMBOL_YYEOF = 0,                      /* "end of file"  */
  YYSYMBOL_YYerror = 1,                    /* error  */
  YYSYMBOL_YYUNDEF = 2,                    /* "invalid token"  */
  YYSYMBOL_INTEGER = 3,                    /* INTEGER  */
  YYSYMBOL_UINT64 = 4,                     /* UINT64  */
  YYSYMBOL_DOUBLE = 5,                     /* DOUBLE  */
  YYSYMBOL_FLOAT = 6,                      /* FLOAT  */
  YYSYMBOL_IDENTIFIER = 7,                 /* IDENTIFIER  */
  YYSYMBOL_PATH_IDENTIFIER = 8,            /* PATH_IDENTIFIER  */
  YYSYMBOL_IDENTIFIER_LIST = 9,            /* IDENTIFIER_LIST  */
  YYSYMBOL_TOK_STRING = 10,                /* TOK_STRING  */
  YYSYMBOL_TOK_CHAR = 11,                  /* TOK_CHAR  */
  YYSYMBOL_TRUE = 12,                      /* TRUE  */
  YYSYMBOL_FALSE = 13,                     /* FALSE  */
  YYSYMBOL_PIPE = 14,                      /* PIPE  */
  YYSYMBOL_EXTERN = 15,                    /* EXTERN  */
  YYSYMBOL_TRIPLE_DOT = 16,                /* TRIPLE_DOT  */
  YYSYMBOL_DOUBLE_DOT = 17,                /* DOUBLE_DOT  */
  YYSYMBOL_LET = 18,                       /* LET  */
  YYSYMBOL_FN = 19,                        /* FN  */
  YYSYMBOL_MODULE = 20,                    /* MODULE  */
  YYSYMBOL_MATCH = 21,                     /* MATCH  */
  YYSYMBOL_WITH = 22,                      /* WITH  */
  YYSYMBOL_ARROW = 23,                     /* ARROW  */
  YYSYMBOL_DOUBLE_COLON = 24,              /* DOUBLE_COLON  */
  YYSYMBOL_TOK_VOID = 25,                  /* TOK_VOID  */
  YYSYMBOL_IN = 26,                        /* IN  */
  YYSYMBOL_AND = 27,                       /* AND  */
  YYSYMBOL_ASYNC = 28,                     /* ASYNC  */
  YYSYMBOL_DOUBLE_AT = 29,                 /* DOUBLE_AT  */
  YYSYMBOL_AT = 30,                        /* AT  */
  YYSYMBOL_THUNK = 31,                     /* THUNK  */
  YYSYMBOL_IMPORT = 32,                    /* IMPORT  */
  YYSYMBOL_OPEN = 33,                      /* OPEN  */
  YYSYMBOL_IMPLEMENTS = 34,                /* IMPLEMENTS  */
  YYSYMBOL_AMPERSAND = 35,                 /* AMPERSAND  */
  YYSYMBOL_TYPE = 36,                      /* TYPE  */
  YYSYMBOL_TEST_ID = 37,                   /* TEST_ID  */
  YYSYMBOL_MUT = 38,                       /* MUT  */
  YYSYMBOL_THEN = 39,                      /* THEN  */
  YYSYMBOL_ELSE = 40,                      /* ELSE  */
  YYSYMBOL_YIELD = 41,                     /* YIELD  */
  YYSYMBOL_FOR = 42,                       /* FOR  */
  YYSYMBOL_IF = 43,                        /* IF  */
  YYSYMBOL_OF = 44,                        /* OF  */
  YYSYMBOL_FSTRING_START = 45,             /* FSTRING_START  */
  YYSYMBOL_FSTRING_END = 46,               /* FSTRING_END  */
  YYSYMBOL_FSTRING_INTERP_START = 47,      /* FSTRING_INTERP_START  */
  YYSYMBOL_FSTRING_INTERP_END = 48,        /* FSTRING_INTERP_END  */
  YYSYMBOL_FSTRING_TEXT = 49,              /* FSTRING_TEXT  */
  YYSYMBOL_50_ = 50,                       /* '|'  */
  YYSYMBOL_MATCH_BODY_PREC = 51,           /* MATCH_BODY_PREC  */
  YYSYMBOL_DOUBLE_AMP = 52,                /* DOUBLE_AMP  */
  YYSYMBOL_DOUBLE_PIPE = 53,               /* DOUBLE_PIPE  */
  YYSYMBOL_GE = 54,                        /* GE  */
  YYSYMBOL_LE = 55,                        /* LE  */
  YYSYMBOL_EQ = 56,                        /* EQ  */
  YYSYMBOL_NE = 57,                        /* NE  */
  YYSYMBOL_58_ = 58,                       /* '>'  */
  YYSYMBOL_59_ = 59,                       /* '<'  */
  YYSYMBOL_60_ = 60,                       /* '+'  */
  YYSYMBOL_61_ = 61,                       /* '-'  */
  YYSYMBOL_62_ = 62,                       /* '*'  */
  YYSYMBOL_63_ = 63,                       /* '/'  */
  YYSYMBOL_MODULO = 64,                    /* MODULO  */
  YYSYMBOL_65_ = 65,                       /* ','  */
  YYSYMBOL_66_ = 66,                       /* ':'  */
  YYSYMBOL_APPLICATION = 67,               /* APPLICATION  */
  YYSYMBOL_68_ = 68,                       /* '.'  */
  YYSYMBOL_UMINUS = 69,                    /* UMINUS  */
  YYSYMBOL_BANG = 70,                      /* BANG  */
  YYSYMBOL_71_ = 71,                       /* ';'  */
  YYSYMBOL_72_ = 72,                       /* '='  */
  YYSYMBOL_73_ = 73,                       /* '['  */
  YYSYMBOL_74_ = 74,                       /* ']'  */
  YYSYMBOL_75_ = 75,                       /* '('  */
  YYSYMBOL_76_ = 76,                       /* ')'  */
  YYSYMBOL_77___ = 77,                     /* '_'  */
  YYSYMBOL_YYACCEPT = 78,                  /* $accept  */
  YYSYMBOL_program = 79,                   /* program  */
  YYSYMBOL_expr = 80,                      /* expr  */
  YYSYMBOL_atom_expr = 81,                 /* atom_expr  */
  YYSYMBOL_simple_expr = 82,               /* simple_expr  */
  YYSYMBOL_expr_sequence = 83,             /* expr_sequence  */
  YYSYMBOL_let_binding = 84,               /* let_binding  */
  YYSYMBOL_lambda_expr = 85,               /* lambda_expr  */
  YYSYMBOL_lambda_args = 86,               /* lambda_args  */
  YYSYMBOL_lambda_arg = 87,                /* lambda_arg  */
  YYSYMBOL_list = 88,                      /* list  */
  YYSYMBOL_array = 89,                     /* array  */
  YYSYMBOL_tuple = 90,                     /* tuple  */
  YYSYMBOL_named_tuple = 91,               /* named_tuple  */
  YYSYMBOL_named_expr = 92,                /* named_expr  */
  YYSYMBOL_named_expr_list = 93,           /* named_expr_list  */
  YYSYMBOL_expr_list = 94,                 /* expr_list  */
  YYSYMBOL_match_expr = 95,                /* match_expr  */
  YYSYMBOL_match_test_clause = 96,         /* match_test_clause  */
  YYSYMBOL_match_branches = 97,            /* match_branches  */
  YYSYMBOL_fstring = 98,                   /* fstring  */
  YYSYMBOL_fstring_parts = 99,             /* fstring_parts  */
  YYSYMBOL_fstring_part = 100,             /* fstring_part  */
  YYSYMBOL_type_decl = 101,                /* type_decl  */
  YYSYMBOL_type_args = 102,                /* type_args  */
  YYSYMBOL_fn_signature = 103,             /* fn_signature  */
  YYSYMBOL_tuple_type = 104,               /* tuple_type  */
  YYSYMBOL_type_expr = 105,                /* type_expr  */
  YYSYMBOL_type_expr_no_tuple = 106,       /* type_expr_no_tuple  */
  YYSYMBOL_type_atom = 107                 /* type_atom  */
};
typedef enum yysymbol_kind_t yysymbol_kind_t;




#ifdef short
# undef short
#endif

/* On compilers that do not define __PTRDIFF_MAX__ etc., make sure
   <limits.h> and (if available) <stdint.h> are included
   so that the code can choose integer types of a good width.  */

#ifndef __PTRDIFF_MAX__
# include <limits.h> /* INFRINGES ON USER NAME SPACE */
# if defined __STDC_VERSION__ && 199901 <= __STDC_VERSION__
#  include <stdint.h> /* INFRINGES ON USER NAME SPACE */
#  define YY_STDINT_H
# endif
#endif

/* Narrow types that promote to a signed type and that can represent a
   signed or unsigned integer of at least N bits.  In tables they can
   save space and decrease cache pressure.  Promoting to a signed type
   helps avoid bugs in integer arithmetic.  */

#ifdef __INT_LEAST8_MAX__
typedef __INT_LEAST8_TYPE__ yytype_int8;
#elif defined YY_STDINT_H
typedef int_least8_t yytype_int8;
#else
typedef signed char yytype_int8;
#endif

#ifdef __INT_LEAST16_MAX__
typedef __INT_LEAST16_TYPE__ yytype_int16;
#elif defined YY_STDINT_H
typedef int_least16_t yytype_int16;
#else
typedef short yytype_int16;
#endif

/* Work around bug in HP-UX 11.23, which defines these macros
   incorrectly for preprocessor constants.  This workaround can likely
   be removed in 2023, as HPE has promised support for HP-UX 11.23
   (aka HP-UX 11i v2) only through the end of 2022; see Table 2 of
   <https://h20195.www2.hpe.com/V2/getpdf.aspx/4AA4-7673ENW.pdf>.  */
#ifdef __hpux
# undef UINT_LEAST8_MAX
# undef UINT_LEAST16_MAX
# define UINT_LEAST8_MAX 255
# define UINT_LEAST16_MAX 65535
#endif

#if defined __UINT_LEAST8_MAX__ && __UINT_LEAST8_MAX__ <= __INT_MAX__
typedef __UINT_LEAST8_TYPE__ yytype_uint8;
#elif (!defined __UINT_LEAST8_MAX__ && defined YY_STDINT_H \
       && UINT_LEAST8_MAX <= INT_MAX)
typedef uint_least8_t yytype_uint8;
#elif !defined __UINT_LEAST8_MAX__ && UCHAR_MAX <= INT_MAX
typedef unsigned char yytype_uint8;
#else
typedef short yytype_uint8;
#endif

#if defined __UINT_LEAST16_MAX__ && __UINT_LEAST16_MAX__ <= __INT_MAX__
typedef __UINT_LEAST16_TYPE__ yytype_uint16;
#elif (!defined __UINT_LEAST16_MAX__ && defined YY_STDINT_H \
       && UINT_LEAST16_MAX <= INT_MAX)
typedef uint_least16_t yytype_uint16;
#elif !defined __UINT_LEAST16_MAX__ && USHRT_MAX <= INT_MAX
typedef unsigned short yytype_uint16;
#else
typedef int yytype_uint16;
#endif

#ifndef YYPTRDIFF_T
# if defined __PTRDIFF_TYPE__ && defined __PTRDIFF_MAX__
#  define YYPTRDIFF_T __PTRDIFF_TYPE__
#  define YYPTRDIFF_MAXIMUM __PTRDIFF_MAX__
# elif defined PTRDIFF_MAX
#  ifndef ptrdiff_t
#   include <stddef.h> /* INFRINGES ON USER NAME SPACE */
#  endif
#  define YYPTRDIFF_T ptrdiff_t
#  define YYPTRDIFF_MAXIMUM PTRDIFF_MAX
# else
#  define YYPTRDIFF_T long
#  define YYPTRDIFF_MAXIMUM LONG_MAX
# endif
#endif

#ifndef YYSIZE_T
# ifdef __SIZE_TYPE__
#  define YYSIZE_T __SIZE_TYPE__
# elif defined size_t
#  define YYSIZE_T size_t
# elif defined __STDC_VERSION__ && 199901 <= __STDC_VERSION__
#  include <stddef.h> /* INFRINGES ON USER NAME SPACE */
#  define YYSIZE_T size_t
# else
#  define YYSIZE_T unsigned
# endif
#endif

#define YYSIZE_MAXIMUM                                  \
  YY_CAST (YYPTRDIFF_T,                                 \
           (YYPTRDIFF_MAXIMUM < YY_CAST (YYSIZE_T, -1)  \
            ? YYPTRDIFF_MAXIMUM                         \
            : YY_CAST (YYSIZE_T, -1)))

#define YYSIZEOF(X) YY_CAST (YYPTRDIFF_T, sizeof (X))


/* Stored state numbers (used for stacks). */
typedef yytype_int16 yy_state_t;

/* State numbers in computations.  */
typedef int yy_state_fast_t;

#ifndef YY_
# if defined YYENABLE_NLS && YYENABLE_NLS
#  if ENABLE_NLS
#   include <libintl.h> /* INFRINGES ON USER NAME SPACE */
#   define YY_(Msgid) dgettext ("bison-runtime", Msgid)
#  endif
# endif
# ifndef YY_
#  define YY_(Msgid) Msgid
# endif
#endif


#ifndef YY_ATTRIBUTE_PURE
# if defined __GNUC__ && 2 < __GNUC__ + (96 <= __GNUC_MINOR__)
#  define YY_ATTRIBUTE_PURE __attribute__ ((__pure__))
# else
#  define YY_ATTRIBUTE_PURE
# endif
#endif

#ifndef YY_ATTRIBUTE_UNUSED
# if defined __GNUC__ && 2 < __GNUC__ + (7 <= __GNUC_MINOR__)
#  define YY_ATTRIBUTE_UNUSED __attribute__ ((__unused__))
# else
#  define YY_ATTRIBUTE_UNUSED
# endif
#endif

/* Suppress unused-variable warnings by "using" E.  */
#if ! defined lint || defined __GNUC__
# define YY_USE(E) ((void) (E))
#else
# define YY_USE(E) /* empty */
#endif

/* Suppress an incorrect diagnostic about yylval being uninitialized.  */
#if defined __GNUC__ && ! defined __ICC && 406 <= __GNUC__ * 100 + __GNUC_MINOR__
# if __GNUC__ * 100 + __GNUC_MINOR__ < 407
#  define YY_IGNORE_MAYBE_UNINITIALIZED_BEGIN                           \
    _Pragma ("GCC diagnostic push")                                     \
    _Pragma ("GCC diagnostic ignored \"-Wuninitialized\"")
# else
#  define YY_IGNORE_MAYBE_UNINITIALIZED_BEGIN                           \
    _Pragma ("GCC diagnostic push")                                     \
    _Pragma ("GCC diagnostic ignored \"-Wuninitialized\"")              \
    _Pragma ("GCC diagnostic ignored \"-Wmaybe-uninitialized\"")
# endif
# define YY_IGNORE_MAYBE_UNINITIALIZED_END      \
    _Pragma ("GCC diagnostic pop")
#else
# define YY_INITIAL_VALUE(Value) Value
#endif
#ifndef YY_IGNORE_MAYBE_UNINITIALIZED_BEGIN
# define YY_IGNORE_MAYBE_UNINITIALIZED_BEGIN
# define YY_IGNORE_MAYBE_UNINITIALIZED_END
#endif
#ifndef YY_INITIAL_VALUE
# define YY_INITIAL_VALUE(Value) /* Nothing. */
#endif

#if defined __cplusplus && defined __GNUC__ && ! defined __ICC && 6 <= __GNUC__
# define YY_IGNORE_USELESS_CAST_BEGIN                          \
    _Pragma ("GCC diagnostic push")                            \
    _Pragma ("GCC diagnostic ignored \"-Wuseless-cast\"")
# define YY_IGNORE_USELESS_CAST_END            \
    _Pragma ("GCC diagnostic pop")
#endif
#ifndef YY_IGNORE_USELESS_CAST_BEGIN
# define YY_IGNORE_USELESS_CAST_BEGIN
# define YY_IGNORE_USELESS_CAST_END
#endif


#define YY_ASSERT(E) ((void) (0 && (E)))

#if !defined yyoverflow

/* The parser invokes alloca or malloc; define the necessary symbols.  */

# ifdef YYSTACK_USE_ALLOCA
#  if YYSTACK_USE_ALLOCA
#   ifdef __GNUC__
#    define YYSTACK_ALLOC __builtin_alloca
#   elif defined __BUILTIN_VA_ARG_INCR
#    include <alloca.h> /* INFRINGES ON USER NAME SPACE */
#   elif defined _AIX
#    define YYSTACK_ALLOC __alloca
#   elif defined _MSC_VER
#    include <malloc.h> /* INFRINGES ON USER NAME SPACE */
#    define alloca _alloca
#   else
#    define YYSTACK_ALLOC alloca
#    if ! defined _ALLOCA_H && ! defined EXIT_SUCCESS
#     include <stdlib.h> /* INFRINGES ON USER NAME SPACE */
      /* Use EXIT_SUCCESS as a witness for stdlib.h.  */
#     ifndef EXIT_SUCCESS
#      define EXIT_SUCCESS 0
#     endif
#    endif
#   endif
#  endif
# endif

# ifdef YYSTACK_ALLOC
   /* Pacify GCC's 'empty if-body' warning.  */
#  define YYSTACK_FREE(Ptr) do { /* empty */; } while (0)
#  ifndef YYSTACK_ALLOC_MAXIMUM
    /* The OS might guarantee only one guard page at the bottom of the stack,
       and a page size can be as small as 4096 bytes.  So we cannot safely
       invoke alloca (N) if N exceeds 4096.  Use a slightly smaller number
       to allow for a few compiler-allocated temporary stack slots.  */
#   define YYSTACK_ALLOC_MAXIMUM 4032 /* reasonable circa 2006 */
#  endif
# else
#  define YYSTACK_ALLOC YYMALLOC
#  define YYSTACK_FREE YYFREE
#  ifndef YYSTACK_ALLOC_MAXIMUM
#   define YYSTACK_ALLOC_MAXIMUM YYSIZE_MAXIMUM
#  endif
#  if (defined __cplusplus && ! defined EXIT_SUCCESS \
       && ! ((defined YYMALLOC || defined malloc) \
             && (defined YYFREE || defined free)))
#   include <stdlib.h> /* INFRINGES ON USER NAME SPACE */
#   ifndef EXIT_SUCCESS
#    define EXIT_SUCCESS 0
#   endif
#  endif
#  ifndef YYMALLOC
#   define YYMALLOC malloc
#   if ! defined malloc && ! defined EXIT_SUCCESS
void *malloc (YYSIZE_T); /* INFRINGES ON USER NAME SPACE */
#   endif
#  endif
#  ifndef YYFREE
#   define YYFREE free
#   if ! defined free && ! defined EXIT_SUCCESS
void free (void *); /* INFRINGES ON USER NAME SPACE */
#   endif
#  endif
# endif
#endif /* !defined yyoverflow */

#if (! defined yyoverflow \
     && (! defined __cplusplus \
         || (defined YYLTYPE_IS_TRIVIAL && YYLTYPE_IS_TRIVIAL \
             && defined YYSTYPE_IS_TRIVIAL && YYSTYPE_IS_TRIVIAL)))

/* A type that is properly aligned for any stack member.  */
union yyalloc
{
  yy_state_t yyss_alloc;
  YYSTYPE yyvs_alloc;
  YYLTYPE yyls_alloc;
};

/* The size of the maximum gap between one aligned stack and the next.  */
# define YYSTACK_GAP_MAXIMUM (YYSIZEOF (union yyalloc) - 1)

/* The size of an array large to enough to hold all stacks, each with
   N elements.  */
# define YYSTACK_BYTES(N) \
     ((N) * (YYSIZEOF (yy_state_t) + YYSIZEOF (YYSTYPE) \
             + YYSIZEOF (YYLTYPE)) \
      + 2 * YYSTACK_GAP_MAXIMUM)

# define YYCOPY_NEEDED 1

/* Relocate STACK from its old location to the new one.  The
   local variables YYSIZE and YYSTACKSIZE give the old and new number of
   elements in the stack, and YYPTR gives the new location of the
   stack.  Advance YYPTR to a properly aligned location for the next
   stack.  */
# define YYSTACK_RELOCATE(Stack_alloc, Stack)                           \
    do                                                                  \
      {                                                                 \
        YYPTRDIFF_T yynewbytes;                                         \
        YYCOPY (&yyptr->Stack_alloc, Stack, yysize);                    \
        Stack = &yyptr->Stack_alloc;                                    \
        yynewbytes = yystacksize * YYSIZEOF (*Stack) + YYSTACK_GAP_MAXIMUM; \
        yyptr += yynewbytes / YYSIZEOF (*yyptr);                        \
      }                                                                 \
    while (0)

#endif

#if defined YYCOPY_NEEDED && YYCOPY_NEEDED
/* Copy COUNT objects from SRC to DST.  The source and destination do
   not overlap.  */
# ifndef YYCOPY
#  if defined __GNUC__ && 1 < __GNUC__
#   define YYCOPY(Dst, Src, Count) \
      __builtin_memcpy (Dst, Src, YY_CAST (YYSIZE_T, (Count)) * sizeof (*(Src)))
#  else
#   define YYCOPY(Dst, Src, Count)              \
      do                                        \
        {                                       \
          YYPTRDIFF_T yyi;                      \
          for (yyi = 0; yyi < (Count); yyi++)   \
            (Dst)[yyi] = (Src)[yyi];            \
        }                                       \
      while (0)
#  endif
# endif
#endif /* !YYCOPY_NEEDED */

/* YYFINAL -- State number of the termination state.  */
#define YYFINAL  100
/* YYLAST -- Last index in YYTABLE.  */
#define YYLAST   2802

/* YYNTOKENS -- Number of terminals.  */
#define YYNTOKENS  78
/* YYNNTS -- Number of nonterminals.  */
#define YYNNTS  30
/* YYNRULES -- Number of rules.  */
#define YYNRULES  168
/* YYNSTATES -- Number of states.  */
#define YYNSTATES  352

/* YYMAXUTOK -- Last valid token kind.  */
#define YYMAXUTOK   315


/* YYTRANSLATE(TOKEN-NUM) -- Symbol number corresponding to TOKEN-NUM
   as returned by yylex, with out-of-bounds checking.  */
#define YYTRANSLATE(YYX)                                \
  (0 <= (YYX) && (YYX) <= YYMAXUTOK                     \
   ? YY_CAST (yysymbol_kind_t, yytranslate[YYX])        \
   : YYSYMBOL_YYUNDEF)

/* YYTRANSLATE[TOKEN-NUM] -- Symbol number corresponding to TOKEN-NUM
   as returned by yylex.  */
static const yytype_int8 yytranslate[] =
{
       0,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
      75,    76,    62,    60,    65,    61,    68,    63,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,    66,    71,
      59,    72,    58,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,    73,     2,    74,     2,    77,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,    50,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     2,     2,     2,     2,
       2,     2,     2,     2,     2,     2,     1,     2,     3,     4,
       5,     6,     7,     8,     9,    10,    11,    12,    13,    14,
      15,    16,    17,    18,    19,    20,    21,    22,    23,    24,
      25,    26,    27,    28,    29,    30,    31,    32,    33,    34,
      35,    36,    37,    38,    39,    40,    41,    42,    43,    44,
      45,    46,    47,    48,    49,    51,    52,    53,    54,    55,
      56,    57,    64,    67,    69,    70
};

#if YYDEBUG
/* YYRLINE[YYN] -- Source line where rule number YYN was defined.  */
static const yytype_int16 yyrline[] =
{
       0,   151,   151,   152,   153,   158,   159,   160,   161,   162,
     163,   164,   165,   166,   167,   168,   169,   170,   171,   172,
     173,   174,   175,   176,   177,   178,   179,   180,   181,   182,
     183,   184,   185,   191,   192,   193,   194,   198,   199,   206,
     216,   217,   218,   219,   220,   221,   222,   223,   224,   225,
     226,   227,   228,   229,   230,   231,   232,   233,   234,   236,
     238,   239,   240,   241,   242,   243,   244,   245,   246,   247,
     248,   249,   250,   251,   252,   253,   254,   259,   260,   262,
     266,   273,   281,   282,   285,   287,   289,   298,   299,   305,
     307,   315,   326,   327,   328,   329,   330,   331,   332,   333,
     334,   340,   341,   342,   343,   350,   351,   352,   353,   354,
     355,   359,   360,   361,   362,   367,   368,   369,   373,   374,
     375,   380,   381,   382,   386,   390,   394,   395,   399,   400,
     404,   405,   406,   410,   411,   414,   415,   416,   419,   423,
     424,   428,   429,   433,   440,   447,   463,   482,   483,   486,
     487,   491,   492,   496,   497,   501,   502,   503,   504,   505,
     509,   510,   511,   512,   513,   514,   515,   516,   517
};
#endif

/** Accessing symbol of state STATE.  */
#define YY_ACCESSING_SYMBOL(State) YY_CAST (yysymbol_kind_t, yystos[State])

#if YYDEBUG || 0
/* The user-facing name of the symbol whose (internal) number is
   YYSYMBOL.  No bounds checking.  */
static const char *yysymbol_name (yysymbol_kind_t yysymbol) YY_ATTRIBUTE_UNUSED;

/* YYTNAME[SYMBOL-NUM] -- String name of the symbol SYMBOL-NUM.
   First, the terminals, then, starting at YYNTOKENS, nonterminals.  */
static const char *const yytname[] =
{
  "\"end of file\"", "error", "\"invalid token\"", "INTEGER", "UINT64",
  "DOUBLE", "FLOAT", "IDENTIFIER", "PATH_IDENTIFIER", "IDENTIFIER_LIST",
  "TOK_STRING", "TOK_CHAR", "TRUE", "FALSE", "PIPE", "EXTERN",
  "TRIPLE_DOT", "DOUBLE_DOT", "LET", "FN", "MODULE", "MATCH", "WITH",
  "ARROW", "DOUBLE_COLON", "TOK_VOID", "IN", "AND", "ASYNC", "DOUBLE_AT",
  "AT", "THUNK", "IMPORT", "OPEN", "IMPLEMENTS", "AMPERSAND", "TYPE",
  "TEST_ID", "MUT", "THEN", "ELSE", "YIELD", "FOR", "IF", "OF",
  "FSTRING_START", "FSTRING_END", "FSTRING_INTERP_START",
  "FSTRING_INTERP_END", "FSTRING_TEXT", "'|'", "MATCH_BODY_PREC",
  "DOUBLE_AMP", "DOUBLE_PIPE", "GE", "LE", "EQ", "NE", "'>'", "'<'", "'+'",
  "'-'", "'*'", "'/'", "MODULO", "','", "':'", "APPLICATION", "'.'",
  "UMINUS", "BANG", "';'", "'='", "'['", "']'", "'('", "')'", "'_'",
  "$accept", "program", "expr", "atom_expr", "simple_expr",
  "expr_sequence", "let_binding", "lambda_expr", "lambda_args",
  "lambda_arg", "list", "array", "tuple", "named_tuple", "named_expr",
  "named_expr_list", "expr_list", "match_expr", "match_test_clause",
  "match_branches", "fstring", "fstring_parts", "fstring_part",
  "type_decl", "type_args", "fn_signature", "tuple_type", "type_expr",
  "type_expr_no_tuple", "type_atom", YY_NULLPTR
};

static const char *
yysymbol_name (yysymbol_kind_t yysymbol)
{
  return yytname[yysymbol];
}
#endif

#define YYPACT_NINF (-263)

#define yypact_value_is_default(Yyn) \
  ((Yyn) == YYPACT_NINF)

#define YYTABLE_NINF (-154)

#define yytable_value_is_error(Yyn) \
  0

/* YYPACT[STATE-NUM] -- Index in YYTABLE of the portion describing
   STATE-NUM.  */
static const yytype_int16 yypact[] =
{
     819,  -263,  -263,  -263,  -263,  -263,  -263,  -263,  -263,  -263,
    -263,  -263,  1058,     2,     3,  2653,  -263,  2653,   251,   264,
      13,  2653,    26,  2653,  -263,  2653,  2134,   912,    37,  1915,
     -23,  -263,   -25,    39,  -263,  -263,  -263,  -263,  -263,  -263,
    -263,  -263,    24,    44,    86,  2653,   985,  -263,  1915,   107,
     -33,   158,    45,  2653,     8,    -5,   116,    11,  1404,  1915,
    -263,  -263,  -263,  -263,  -263,  -263,    17,    19,  1915,   124,
    1477,   229,   388,  2299,  -263,   148,    94,   136,  1105,    18,
     138,   150,   169,   176,   184,   186,   190,   191,   192,   201,
     203,   204,   205,   206,   207,  1287,   164,  -263,    -1,   111,
    -263,  2653,  2653,  2653,  2653,  2653,  2653,  2653,  2653,  2653,
    2653,  2653,  2653,  2653,  2653,  2653,  2653,  2653,  2372,  2134,
     -23,   180,   217,   865,  2653,    77,   278,  2207,  2653,  2653,
      91,   145,   132,  2653,  2653,  2653,  1152,   140,  1152,    55,
     211,  2653,  1152,  1152,   149,  -263,   173,  -263,   173,  2653,
    2653,  -263,  2653,  -263,  -263,   216,   -36,  2418,  -263,  2653,
    -263,  -263,   123,   268,   126,  -263,  -263,  -263,  -263,  -263,
    -263,  -263,  -263,  -263,  -263,  -263,  -263,  -263,  -263,  -263,
    -263,  1198,  -263,   280,  -263,  1361,  -263,  1988,   388,   161,
    2061,  2461,  2461,  2696,  2696,  2696,  2696,  2696,  2696,  2727,
    2727,   478,   478,  2085,  2653,   161,  1550,  -263,  -263,  -263,
    1915,  1915,  -263,   220,   274,   287,  1915,  1915,  1915,  2653,
     223,   230,  1915,  1915,  1915,   238,  -263,   239,   226,  2653,
     173,  1915,   240,   241,  2653,   263,   -28,  -263,    51,   173,
     291,   250,   294,    22,   300,   294,  1623,  1696,  1769,  -263,
     245,  2534,  -263,  1915,  2253,  1152,  1152,   254,  -263,  -263,
    1915,  2607,  -263,   142,   173,   213,  1915,  2653,   507,   585,
     173,  1915,   -20,   663,   741,  1842,   298,  1244,    51,   173,
     315,   320,  -263,   260,   -19,    67,   173,   173,   173,    51,
     173,  -263,  2653,  2653,  -263,  -263,   252,   115,   166,   167,
    -263,   293,  -263,   291,   294,   308,  -263,  1915,  -263,   -17,
    -263,  2653,  2653,   305,   306,  -263,   307,  -263,  -263,   134,
    -263,   144,   294,  -263,   294,  -263,  -263,  1915,  1915,  -263,
     309,   127,  -263,  -263,  -263,   173,  -263,  1915,  1915,  2653,
    2653,  -263,  -263,  1152,  1152,   291,  1915,  1915,   168,   170,
    -263,  -263
};

/* YYDEFACT[STATE-NUM] -- Default reduction number in state STATE-NUM.
   Performed when YYTABLE does not specify something else to do.  Zero
   means the default is an error.  */
static const yytype_uint8 yydefact[] =
{
       0,    79,    40,    41,    42,    43,    47,    31,    44,    54,
      45,    46,     0,     0,     0,     0,    48,     0,     0,     0,
       0,     0,     0,     0,   139,     0,     0,     0,     0,    77,
       5,    37,     3,    26,    89,    49,    50,    52,    51,    27,
      53,    28,    47,    48,     0,     0,     0,   114,   128,     0,
       0,   111,     0,     0,     0,   105,     0,     0,     0,    29,
      94,    92,    96,    95,    93,    97,   144,   146,     6,     0,
       0,     0,    30,     0,   115,     0,    47,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,    77,     0,   126,     0,     0,
       1,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       8,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,    47,     0,     0,     0,     0,     0,     0,     0,   108,
       0,     0,     0,     0,     0,   147,     0,   148,     0,     0,
       0,   138,     0,   141,   140,     0,     0,     0,   116,     0,
      76,    73,    47,     0,     0,    75,    67,    68,    69,    70,
      72,    71,    66,    65,    60,    61,    62,    63,    64,    74,
     121,     0,    55,     0,   124,     0,   122,    22,    24,    25,
       7,    16,    17,    18,    19,    21,    20,    15,    14,     9,
      10,    11,    12,    13,     0,    23,   128,    39,    38,    80,
      78,    88,   113,     0,     0,     0,    82,    87,    81,     0,
      76,   122,    84,   129,    85,     0,   112,     0,     0,     0,
       0,   106,     0,     0,     0,   130,   160,   167,     0,     0,
     158,   154,   143,   153,   155,   145,     0,   132,     0,   118,
       0,     0,   117,   125,     0,     0,     0,     0,   127,   123,
      36,     0,    33,     0,     0,     0,    86,     0,     0,     0,
       0,   109,     0,     0,     0,   133,     0,     0,     0,     0,
       0,     0,   156,   154,     0,   153,     0,     0,     0,     0,
       0,   159,     0,     0,   142,   119,     0,     0,     0,     0,
      34,    24,    98,    83,     0,     0,    99,    91,    89,     0,
     107,     0,     0,     0,     0,   162,   163,   168,   161,     0,
     164,     0,   150,   152,   149,   157,   151,    32,   131,   120,
       0,     0,    57,    56,    35,     0,   110,   134,   135,     0,
       0,   166,   165,     0,     0,   100,   137,   136,     0,     0,
      59,    58
};

/* YYPGOTO[NTERM-NUM].  */
static const yytype_int16 yypgoto[] =
{
    -263,  -263,    -4,   159,  -263,     0,  -263,   -14,   -13,    -7,
    -263,  -263,  -263,  -263,   151,  -263,     9,  -263,    54,  -263,
    -263,  -263,  -263,  -263,  -263,  -262,    98,   -95,  -227,  -208
};

/* YYDEFGOTO[NTERM-NUM].  */
static const yytype_int16 yydefgoto[] =
{
       0,    28,    29,    30,    31,    96,    33,    34,    54,    55,
      35,    36,    37,    38,    97,    98,    50,    39,   276,   235,
      40,    71,   154,    41,    67,   240,   241,   304,   243,   244
};

/* YYTABLE[YYPACT[STATE-NUM]] -- What to do in state STATE-NUM.  If
   positive, shift that token.  If negative, reduce the rule whose
   number is the opposite.  If YYTABLE_NINF, syntax error.  */
static const yytype_int16 yytable[] =
{
      32,    57,   303,   288,   288,    49,   288,   121,    48,    51,
      51,    58,   285,    59,   250,    51,   278,    68,    51,    70,
      66,    72,    48,    95,   145,    51,   147,    52,    56,   251,
     282,   138,   134,    69,   143,    75,    99,   100,   279,   135,
     280,    48,    95,   163,   281,   122,   123,   139,   125,    48,
     139,   242,   316,   245,   130,   132,   310,   320,   236,   336,
     323,   140,   137,   326,   183,   124,   164,   141,   136,    48,
     315,    49,   289,   345,    48,   184,   237,    53,    53,    47,
      47,   325,   156,    53,    51,    47,    53,   290,    47,   146,
     126,   148,   323,    53,   326,    47,   127,   187,   188,   189,
     190,   191,   192,   193,   194,   195,   196,   197,   198,   199,
     200,   201,   202,   203,   205,   206,   128,   289,   212,   210,
     211,   228,    51,   216,   217,   218,   239,   229,    75,   222,
     223,   224,   321,    51,    51,   272,   225,   231,   227,   142,
     330,   236,   232,   233,   284,   246,   247,   125,   248,   256,
     344,   236,    53,   223,    47,   253,   134,   139,   129,   237,
     159,    13,    14,   219,     2,     3,     4,     5,     6,   237,
     160,     8,     9,    10,    11,   309,   185,   210,   102,   133,
     236,   223,   125,   207,   238,   103,    16,   186,   120,   126,
      53,   322,    47,   324,   238,   254,   149,   185,   237,   234,
     260,    53,    53,    47,    47,   134,    24,   120,   221,   239,
     341,   159,   161,   157,   165,   266,   226,   120,   120,   239,
     342,   220,   158,   238,   208,   271,   166,   120,   305,   120,
     275,   120,    13,    14,   119,   181,    27,   268,   269,   268,
     182,   269,   332,   333,   350,   167,   351,   223,   239,   302,
     216,   306,   168,   308,   120,   298,   299,   301,    60,    61,
     169,    62,   170,   307,   210,   210,   171,   172,   173,   210,
     210,    63,    64,   275,    65,   151,   152,   174,   153,   175,
     176,   177,   178,   179,   331,   213,   230,   257,   327,   328,
     249,   255,   263,   264,   265,   267,     2,     3,     4,     5,
       6,   270,  -112,     8,     9,    10,    11,   337,   338,   268,
     269,   273,   274,   277,   286,   287,   291,   288,    16,   295,
     159,   312,   317,   318,   139,   319,   329,   335,   339,   340,
    -153,   314,   343,     0,   258,   346,   347,   283,    24,     0,
       0,     0,     0,   348,   349,     0,   120,   120,   120,   120,
     120,   120,   120,   120,   120,   120,   120,   120,   120,   120,
     120,   120,   120,     0,   120,   120,   119,   334,    27,   120,
     120,     0,     0,     0,     0,   120,   120,   120,     0,     0,
       0,   120,   120,   120,     0,     0,     0,     0,     0,     0,
     120,     2,     3,     4,     5,     6,     0,     0,     8,     9,
      10,    11,     0,     0,     0,   120,   120,   120,     0,     0,
       0,     0,   120,    16,     0,     0,     0,     0,     0,   120,
       0,     0,     0,     0,     0,   120,     0,     0,     0,     0,
     120,     0,     0,    24,   120,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
     120,   119,     0,    27,     0,     0,   120,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     2,     3,     4,     5,     6,   120,   120,     8,     9,
      10,    11,     0,     0,     0,   102,   120,   120,     0,     0,
       0,     0,   103,    16,     0,   120,   120,  -102,   209,     0,
       2,     3,     4,     5,     6,     0,     7,     8,     9,    10,
      11,  -102,     0,    24,  -102,    12,    13,    14,    15,  -102,
    -102,  -102,    16,  -102,     0,     0,  -102,     0,    17,    18,
      19,     0,   117,    20,   118,     0,  -102,  -102,    21,    22,
      23,   119,    24,    27,     0,  -102,     0,  -102,     0,  -102,
    -102,  -102,  -102,  -102,  -102,  -102,  -102,  -102,  -102,  -102,
    -102,  -102,  -102,  -102,     0,     0,     0,    25,  -102,  -102,
      26,  -102,    27,  -102,  -102,  -101,   209,     0,     2,     3,
       4,     5,     6,     0,     7,     8,     9,    10,    11,  -101,
       0,     0,  -101,    12,    13,    14,    15,  -101,  -101,  -101,
      16,  -101,     0,     0,  -101,     0,    17,    18,    19,     0,
       0,    20,     0,     0,  -101,  -101,    21,    22,    23,     0,
      24,     0,     0,  -101,     0,  -101,     0,  -101,  -101,  -101,
    -101,  -101,  -101,  -101,  -101,  -101,  -101,  -101,  -101,  -101,
    -101,  -101,     0,     0,     0,    25,  -101,  -101,    26,  -101,
      27,  -101,  -101,  -104,   209,     0,     2,     3,     4,     5,
       6,     0,     7,     8,     9,    10,    11,  -104,     0,     0,
    -104,    12,    13,    14,    15,  -104,  -104,  -104,    16,  -104,
       0,     0,  -104,     0,    17,    18,    19,     0,     0,    20,
       0,     0,  -104,  -104,    21,    22,    23,     0,    24,     0,
       0,  -104,     0,  -104,     0,  -104,  -104,  -104,  -104,  -104,
    -104,  -104,  -104,  -104,  -104,  -104,  -104,  -104,  -104,  -104,
       0,     0,     0,    25,  -104,  -104,    26,  -104,    27,  -104,
    -104,  -103,   209,     0,     2,     3,     4,     5,     6,     0,
       7,     8,     9,    10,    11,  -103,     0,     0,  -103,    12,
      13,    14,    15,  -103,  -103,  -103,    16,  -103,     0,     0,
    -103,     0,    17,    18,    19,     0,     0,    20,     0,     0,
    -103,  -103,    21,    22,    23,     0,    24,     0,     0,  -103,
       0,  -103,     0,  -103,  -103,  -103,  -103,  -103,  -103,  -103,
    -103,  -103,  -103,  -103,  -103,  -103,  -103,  -103,     0,     0,
       0,    25,  -103,  -103,    26,  -103,    27,  -103,  -103,    -4,
       1,     0,     2,     3,     4,     5,     6,     0,     7,     8,
       9,    10,    11,     0,     0,     0,     0,    12,    13,    14,
      15,     0,     0,     0,    16,     0,     0,     0,     0,     0,
      17,    18,    19,     0,     0,    20,     0,     0,     0,     0,
      21,    22,    23,     0,    24,    -2,   209,     0,     2,     3,
       4,     5,     6,     0,     7,     8,     9,    10,    11,     0,
       0,     0,     0,    12,    13,    14,    15,     0,     0,    25,
      16,     0,    26,     0,    27,     0,    17,    18,    19,     0,
       0,    20,     0,     0,     0,     0,    21,    22,    23,     0,
      24,     0,     0,     1,     0,     2,     3,     4,     5,    76,
       0,     7,     8,     9,    10,    11,    77,     0,     0,     0,
      78,    79,    14,    15,     0,    25,    80,    16,    26,     0,
      27,     0,     0,    17,    18,    19,     0,     0,    20,     0,
       0,     0,     0,    21,    22,    23,     0,    24,     0,     0,
       0,     0,     0,     0,    81,    82,    83,    84,    85,    86,
      87,    88,    89,    90,    91,    92,    93,     0,    94,     0,
       0,     0,    25,     0,     0,    26,     1,    27,     2,     3,
       4,     5,   131,     0,     7,     8,     9,    10,    11,    77,
       0,     0,     0,    78,    79,    14,    15,     0,     0,    80,
      16,     0,     0,     0,     0,     0,    17,    18,    19,     0,
       0,    20,     0,     0,     0,     0,    21,    22,    23,     0,
      24,     0,     0,     0,     0,     0,     0,    81,    82,    83,
      84,    85,    86,    87,    88,    89,    90,    91,    92,    93,
       0,    94,     0,     0,     0,    25,     0,     0,    26,     0,
      27,     2,     3,     4,     5,    42,     0,     7,     8,     9,
      10,    11,     0,     0,     0,     0,    12,    13,    14,    15,
       0,     0,     0,    43,     0,     0,     0,     0,     0,    17,
      18,    19,     0,     0,    20,    44,    45,     0,     0,    21,
      22,    23,     0,    24,     0,     0,     0,     0,     2,     3,
       4,     5,   162,     0,     7,     8,     9,    10,    11,     0,
       0,     0,     0,    12,    13,    14,    15,     0,    25,     0,
      43,    26,     0,    46,     0,    47,    17,    18,    19,     0,
       0,    20,    44,    45,     0,     0,    21,    22,    23,     0,
      24,     0,     0,     1,     0,     2,     3,     4,     5,     6,
       0,     7,     8,     9,    10,    11,     0,     0,     0,     0,
      12,    13,    14,    15,     0,    25,     0,    16,    26,     0,
      46,     0,    47,    17,    18,    19,     0,     0,    20,     0,
       0,     0,     0,    21,    22,    23,     0,    24,     0,   209,
       0,     2,     3,     4,     5,     6,     0,     7,     8,     9,
      10,    11,     0,     0,     0,     0,    12,    13,    14,    15,
       0,     0,    25,    16,     0,    26,     0,    27,     0,    17,
      18,    19,     0,     0,    20,     0,     0,     0,     0,    21,
      22,    23,     0,    24,     0,     0,     0,     2,     3,     4,
       5,     6,     0,     7,     8,     9,    10,    11,     0,     0,
       0,     0,    12,    13,    14,    15,     0,     0,    25,    16,
       0,    26,     0,    27,     0,    17,    18,    19,     0,     0,
      20,     0,     0,     0,     0,    21,    22,    23,     0,    24,
       2,     3,     4,     5,     6,     0,     0,     8,     9,    10,
      11,   101,     0,     0,   102,     0,     0,     0,     0,     0,
       0,   103,    16,     0,    25,     0,   104,    26,     0,    27,
       0,   313,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,    24,     0,     0,     0,     0,     0,     0,   105,
     106,   107,   108,   109,   110,   111,   112,   113,   114,   115,
     116,   117,  -128,   118,     0,     0,     0,     0,     0,     0,
     119,     0,    27,   180,     2,     3,     4,     5,     6,     0,
       7,     8,     9,    10,    11,     0,     0,     0,     0,    12,
      13,    14,    15,     0,     0,     0,    16,     0,     0,     0,
       0,     0,    17,    18,    19,     0,     0,    20,     0,     0,
       0,     0,    21,    22,    23,     0,    24,     2,     3,     4,
       5,     6,     0,     0,     8,     9,    10,    11,   101,     0,
       0,   102,     0,     0,     0,     0,   144,     0,   103,    16,
       0,    25,     0,   104,    26,     0,    27,   259,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,    24,
       0,     0,     0,     0,     0,     0,   105,   106,   107,   108,
     109,   110,   111,   112,   113,   114,   115,   116,   117,     0,
     118,     0,     0,     0,     0,     0,     0,   119,     0,    27,
       2,     3,     4,     5,     6,     0,     0,     8,     9,    10,
      11,   101,     0,     0,   102,     0,     0,     0,     0,     0,
       0,   103,    16,     0,     0,     0,   104,     0,     0,     0,
       0,     0,     0,     0,     0,     0,   150,     0,     0,     0,
       0,     0,    24,     0,     0,     0,     0,     0,     0,   105,
     106,   107,   108,   109,   110,   111,   112,   113,   114,   115,
     116,   117,     0,   118,     0,     0,     0,     0,     0,     0,
     119,     0,    27,     2,     3,     4,     5,     6,     0,     0,
       8,     9,    10,    11,   101,     0,     0,   261,     0,     0,
       0,     0,     0,     0,   103,    16,     0,     0,     0,   104,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,    24,     0,     0,     0,     0,
       0,     0,   105,   106,   107,   108,   109,   110,   111,   112,
     113,   114,   115,   116,   117,     0,   118,     0,     0,     0,
       0,     0,     0,   119,   262,    27,     2,     3,     4,     5,
       6,     0,     0,     8,     9,    10,    11,   101,     0,     0,
     102,     0,     0,     0,     0,     0,     0,   103,    16,   292,
       0,     0,   104,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,    24,     0,
       0,     0,     0,     0,     0,   105,   106,   107,   108,   109,
     110,   111,   112,   113,   114,   115,   116,   117,     0,   118,
       0,     0,     0,     0,     0,     0,   119,     0,    27,     2,
       3,     4,     5,     6,     0,     0,     8,     9,    10,    11,
     101,     0,     0,   102,     0,     0,     0,     0,     0,     0,
     103,    16,     0,     0,     0,   104,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,   293,     0,     0,     0,
       0,    24,     0,     0,     0,     0,     0,     0,   105,   106,
     107,   108,   109,   110,   111,   112,   113,   114,   115,   116,
     117,     0,   118,     0,     0,     0,     0,     0,     0,   119,
       0,    27,     2,     3,     4,     5,     6,     0,     0,     8,
       9,    10,    11,   101,     0,     0,   102,     0,     0,     0,
       0,     0,     0,   103,    16,     0,     0,     0,   104,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,    24,     0,     0,   294,     0,     0,
       0,   105,   106,   107,   108,   109,   110,   111,   112,   113,
     114,   115,   116,   117,     0,   118,     0,     0,     0,     0,
       0,     0,   119,     0,    27,     2,     3,     4,     5,     6,
       0,     0,     8,     9,    10,    11,   101,     0,     0,   102,
       0,     0,     0,     0,     0,     0,   103,    16,     0,     0,
       0,   104,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,   311,     0,    24,     0,     0,
       0,     0,     0,     0,   105,   106,   107,   108,   109,   110,
     111,   112,   113,   114,   115,   116,   117,     0,   118,     0,
       0,     0,     0,     0,     0,   119,     0,    27,     2,     3,
       4,     5,     6,     0,     0,     8,     9,    10,    11,   101,
       0,     0,   102,     0,     0,     0,     0,     0,     0,   103,
      16,     0,     0,     0,   104,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
      24,     0,     0,     0,     0,     0,     0,   105,   106,   107,
     108,   109,   110,   111,   112,   113,   114,   115,   116,   117,
       0,   118,     0,     0,     0,     0,     0,     0,   119,     0,
      27,     2,     3,     4,     5,     6,     0,     0,     8,     9,
      10,    11,     0,     0,     0,   102,     0,     0,     0,     0,
       0,     0,   103,    16,     0,     0,     0,   104,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,    24,     0,     0,     0,     0,     0,     0,
     105,   106,   107,   108,   109,   110,   111,   112,   113,   114,
     115,   116,   117,     0,   118,     0,     0,     0,     0,     0,
       0,   119,     0,    27,     2,     3,     4,     5,     6,     0,
       0,     8,     9,    10,    11,     0,     0,     0,   102,     0,
       0,     0,     0,     0,     0,   103,    16,     0,     2,     3,
       4,     5,     6,     0,     0,     8,     9,    10,    11,     0,
       0,     0,   102,     0,     0,     0,    24,     0,     0,   103,
      16,     0,     0,   105,   106,   107,   108,   109,   110,   111,
     112,   113,   114,   115,   116,   117,     0,   118,     0,     0,
      24,     0,     0,     0,   119,     0,    27,     2,     3,     4,
       5,     6,     0,     7,     8,     9,    10,    11,     0,     0,
       0,   118,    12,    13,    14,    15,     0,     0,   119,    16,
      27,     0,     0,     0,     0,    17,    18,    19,     0,     0,
      20,     0,     0,     0,     0,    21,    22,    23,     0,    24,
       0,     0,     0,     0,    73,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,    25,     0,     0,    26,    74,    27,
       2,     3,     4,     5,     6,     0,     7,     8,     9,    10,
      11,     0,   214,     0,     0,    12,    13,    14,    15,     0,
       0,     0,    16,     0,     0,     0,     0,   215,    17,    18,
      19,     0,     0,    20,     0,     0,     0,     0,    21,    22,
      23,     0,    24,     0,     0,     0,     2,     3,     4,     5,
       6,     0,     7,     8,     9,    10,    11,     0,   214,     0,
       0,    12,   297,    14,    15,     0,     0,    25,    16,     0,
      26,     0,    27,   215,    17,    18,    19,     0,     0,    20,
       0,     0,     0,     0,    21,    22,    23,     0,    24,     0,
       0,     0,     2,     3,     4,     5,     6,     0,     7,     8,
       9,    10,    11,     0,     0,     0,     0,    12,    13,    14,
      15,     0,     0,    25,    16,     0,    26,     0,    27,     0,
      17,    18,    19,     0,     0,    20,     0,     0,     0,     0,
      21,    22,    23,     0,    24,     0,     0,     0,     0,   155,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,    25,
       0,     0,    26,     0,    27,     2,     3,     4,     5,     6,
       0,     7,     8,     9,    10,    11,     0,     0,     0,     0,
      12,    13,    14,    15,     0,     0,     0,    16,     0,     0,
       0,     0,     0,    17,    18,    19,     0,     0,    20,     0,
       0,     0,     0,    21,    22,    23,     0,    24,     0,     0,
       0,     2,     3,     4,     5,     6,     0,     7,     8,     9,
      10,    11,     0,     0,     0,     0,    12,    13,    14,    15,
       0,     0,    25,    16,   204,    26,     0,    27,     0,    17,
      18,    19,     0,     0,    20,     0,     0,     0,     0,    21,
      22,    23,     0,    24,     2,     3,     4,     5,     6,     0,
       0,     8,     9,    10,    11,     0,     0,     0,   102,     0,
       0,     0,     0,     0,     0,   103,    16,     0,    25,     0,
       0,    26,   252,    27,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,    24,     0,     0,     0,
       0,     0,     0,     0,     0,   107,   108,   109,   110,   111,
     112,   113,   114,   115,   116,   117,     0,   118,     0,     0,
       0,     0,     0,     0,   119,     0,    27,     2,     3,     4,
       5,     6,     0,     7,     8,     9,    10,    11,     0,     0,
       0,     0,    12,    13,    14,    15,     0,     0,     0,    16,
       0,     0,     0,     0,     0,    17,    18,    19,     0,     0,
      20,     0,     0,     0,     0,    21,    22,    23,     0,    24,
       0,     0,     0,     0,   296,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,    25,     0,     0,    26,     0,    27,
       2,     3,     4,     5,     6,     0,     7,     8,     9,    10,
      11,     0,     0,     0,     0,    12,    13,    14,    15,     0,
       0,     0,    16,     0,     0,     0,     0,     0,    17,    18,
      19,     0,     0,    20,     0,     0,     0,     0,    21,    22,
      23,     0,    24,     0,     0,     0,     2,     3,     4,     5,
       6,     0,     7,     8,     9,    10,    11,     0,     0,     0,
       0,    12,    13,    14,    15,     0,     0,    25,    16,     0,
      26,   300,    27,     0,    17,    18,    19,     0,     0,    20,
       0,     0,     0,     0,    21,    22,    23,     0,    24,     2,
       3,     4,     5,     6,     0,     0,     8,     9,    10,    11,
       0,     0,     0,   102,     0,     0,     0,     0,     0,     0,
     103,    16,     0,    25,     0,     0,    26,     0,    27,     0,
       2,     3,     4,     5,     6,     0,     0,     8,     9,    10,
      11,    24,     0,     0,   102,     0,     0,     0,     0,     0,
       0,   103,    16,     0,     0,     0,   113,   114,   115,   116,
     117,     0,   118,     0,     0,     0,     0,     0,     0,   119,
       0,    27,    24,     0,     0,     0,     0,     0,     0,     0,
       0,     0,     0,     0,     0,     0,     0,     0,     0,   115,
     116,   117,     0,   118,     0,     0,     0,     0,     0,     0,
     119,     0,    27
};

static const yytype_int16 yycheck[] =
{
       0,    14,   264,    23,    23,    12,    23,    30,    12,     7,
       7,    15,   239,    17,    50,     7,    44,    21,     7,    23,
       7,    25,    26,    27,     7,     7,     7,    25,    25,    65,
     238,    23,    65,     7,    23,    26,    27,     0,    66,    72,
      68,    45,    46,    25,    72,    68,    71,    54,    24,    53,
      57,   146,   279,   148,    45,    46,    76,    76,     7,    76,
     287,    66,    53,   290,    65,    26,    79,    72,    23,    73,
     278,    78,    50,   335,    78,    76,    25,    75,    75,    77,
      77,   289,    73,    75,     7,    77,    75,    65,    77,    72,
      66,    72,   319,    75,   321,    77,    72,   101,   102,   103,
     104,   105,   106,   107,   108,   109,   110,   111,   112,   113,
     114,   115,   116,   117,   118,   119,    72,    50,   125,   123,
     124,    66,     7,   127,   128,   129,    75,    72,   119,   133,
     134,   135,    65,     7,     7,   230,   136,   141,   138,    23,
      25,     7,   142,   143,   239,   149,   150,    24,   152,    23,
      23,     7,    75,   157,    77,   159,    65,   164,    72,    25,
      66,    19,    20,    72,     3,     4,     5,     6,     7,    25,
      76,    10,    11,    12,    13,   270,    65,   181,    17,    72,
       7,   185,    24,     3,    50,    24,    25,    76,    29,    66,
      75,   286,    77,   288,    50,    72,    72,    65,    25,    50,
     204,    75,    75,    77,    77,    65,    45,    48,    76,    75,
      76,    66,    76,    65,    76,   219,    76,    58,    59,    75,
      76,    76,    74,    50,     7,   229,    76,    68,    15,    70,
     234,    72,    19,    20,    73,    71,    75,    71,    71,    71,
      76,    71,    76,    76,    76,    76,    76,   251,    75,   263,
     254,   265,    76,   267,    95,   255,   256,   261,     7,     8,
      76,    10,    76,   267,   268,   269,    76,    76,    76,   273,
     274,     7,     8,   277,    10,    46,    47,    76,    49,    76,
      76,    76,    76,    76,   297,     7,    75,     7,   292,   293,
      74,    23,    72,    19,     7,    72,     3,     4,     5,     6,
       7,    75,    72,    10,    11,    12,    13,   311,   312,    71,
      71,    71,    71,    50,    23,    65,    16,    23,    25,    74,
      66,    23,     7,     3,   331,    65,    74,    19,    23,    23,
      23,   277,    23,    -1,   183,   339,   340,   239,    45,    -1,
      -1,    -1,    -1,   343,   344,    -1,   187,   188,   189,   190,
     191,   192,   193,   194,   195,   196,   197,   198,   199,   200,
     201,   202,   203,    -1,   205,   206,    73,    74,    75,   210,
     211,    -1,    -1,    -1,    -1,   216,   217,   218,    -1,    -1,
      -1,   222,   223,   224,    -1,    -1,    -1,    -1,    -1,    -1,
     231,     3,     4,     5,     6,     7,    -1,    -1,    10,    11,
      12,    13,    -1,    -1,    -1,   246,   247,   248,    -1,    -1,
      -1,    -1,   253,    25,    -1,    -1,    -1,    -1,    -1,   260,
      -1,    -1,    -1,    -1,    -1,   266,    -1,    -1,    -1,    -1,
     271,    -1,    -1,    45,   275,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
     301,    73,    -1,    75,    -1,    -1,   307,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,     3,     4,     5,     6,     7,   327,   328,    10,    11,
      12,    13,    -1,    -1,    -1,    17,   337,   338,    -1,    -1,
      -1,    -1,    24,    25,    -1,   346,   347,     0,     1,    -1,
       3,     4,     5,     6,     7,    -1,     9,    10,    11,    12,
      13,    14,    -1,    45,    17,    18,    19,    20,    21,    22,
      23,    24,    25,    26,    -1,    -1,    29,    -1,    31,    32,
      33,    -1,    64,    36,    66,    -1,    39,    40,    41,    42,
      43,    73,    45,    75,    -1,    48,    -1,    50,    -1,    52,
      53,    54,    55,    56,    57,    58,    59,    60,    61,    62,
      63,    64,    65,    66,    -1,    -1,    -1,    70,    71,    72,
      73,    74,    75,    76,    77,     0,     1,    -1,     3,     4,
       5,     6,     7,    -1,     9,    10,    11,    12,    13,    14,
      -1,    -1,    17,    18,    19,    20,    21,    22,    23,    24,
      25,    26,    -1,    -1,    29,    -1,    31,    32,    33,    -1,
      -1,    36,    -1,    -1,    39,    40,    41,    42,    43,    -1,
      45,    -1,    -1,    48,    -1,    50,    -1,    52,    53,    54,
      55,    56,    57,    58,    59,    60,    61,    62,    63,    64,
      65,    66,    -1,    -1,    -1,    70,    71,    72,    73,    74,
      75,    76,    77,     0,     1,    -1,     3,     4,     5,     6,
       7,    -1,     9,    10,    11,    12,    13,    14,    -1,    -1,
      17,    18,    19,    20,    21,    22,    23,    24,    25,    26,
      -1,    -1,    29,    -1,    31,    32,    33,    -1,    -1,    36,
      -1,    -1,    39,    40,    41,    42,    43,    -1,    45,    -1,
      -1,    48,    -1,    50,    -1,    52,    53,    54,    55,    56,
      57,    58,    59,    60,    61,    62,    63,    64,    65,    66,
      -1,    -1,    -1,    70,    71,    72,    73,    74,    75,    76,
      77,     0,     1,    -1,     3,     4,     5,     6,     7,    -1,
       9,    10,    11,    12,    13,    14,    -1,    -1,    17,    18,
      19,    20,    21,    22,    23,    24,    25,    26,    -1,    -1,
      29,    -1,    31,    32,    33,    -1,    -1,    36,    -1,    -1,
      39,    40,    41,    42,    43,    -1,    45,    -1,    -1,    48,
      -1,    50,    -1,    52,    53,    54,    55,    56,    57,    58,
      59,    60,    61,    62,    63,    64,    65,    66,    -1,    -1,
      -1,    70,    71,    72,    73,    74,    75,    76,    77,     0,
       1,    -1,     3,     4,     5,     6,     7,    -1,     9,    10,
      11,    12,    13,    -1,    -1,    -1,    -1,    18,    19,    20,
      21,    -1,    -1,    -1,    25,    -1,    -1,    -1,    -1,    -1,
      31,    32,    33,    -1,    -1,    36,    -1,    -1,    -1,    -1,
      41,    42,    43,    -1,    45,     0,     1,    -1,     3,     4,
       5,     6,     7,    -1,     9,    10,    11,    12,    13,    -1,
      -1,    -1,    -1,    18,    19,    20,    21,    -1,    -1,    70,
      25,    -1,    73,    -1,    75,    -1,    31,    32,    33,    -1,
      -1,    36,    -1,    -1,    -1,    -1,    41,    42,    43,    -1,
      45,    -1,    -1,     1,    -1,     3,     4,     5,     6,     7,
      -1,     9,    10,    11,    12,    13,    14,    -1,    -1,    -1,
      18,    19,    20,    21,    -1,    70,    24,    25,    73,    -1,
      75,    -1,    -1,    31,    32,    33,    -1,    -1,    36,    -1,
      -1,    -1,    -1,    41,    42,    43,    -1,    45,    -1,    -1,
      -1,    -1,    -1,    -1,    52,    53,    54,    55,    56,    57,
      58,    59,    60,    61,    62,    63,    64,    -1,    66,    -1,
      -1,    -1,    70,    -1,    -1,    73,     1,    75,     3,     4,
       5,     6,     7,    -1,     9,    10,    11,    12,    13,    14,
      -1,    -1,    -1,    18,    19,    20,    21,    -1,    -1,    24,
      25,    -1,    -1,    -1,    -1,    -1,    31,    32,    33,    -1,
      -1,    36,    -1,    -1,    -1,    -1,    41,    42,    43,    -1,
      45,    -1,    -1,    -1,    -1,    -1,    -1,    52,    53,    54,
      55,    56,    57,    58,    59,    60,    61,    62,    63,    64,
      -1,    66,    -1,    -1,    -1,    70,    -1,    -1,    73,    -1,
      75,     3,     4,     5,     6,     7,    -1,     9,    10,    11,
      12,    13,    -1,    -1,    -1,    -1,    18,    19,    20,    21,
      -1,    -1,    -1,    25,    -1,    -1,    -1,    -1,    -1,    31,
      32,    33,    -1,    -1,    36,    37,    38,    -1,    -1,    41,
      42,    43,    -1,    45,    -1,    -1,    -1,    -1,     3,     4,
       5,     6,     7,    -1,     9,    10,    11,    12,    13,    -1,
      -1,    -1,    -1,    18,    19,    20,    21,    -1,    70,    -1,
      25,    73,    -1,    75,    -1,    77,    31,    32,    33,    -1,
      -1,    36,    37,    38,    -1,    -1,    41,    42,    43,    -1,
      45,    -1,    -1,     1,    -1,     3,     4,     5,     6,     7,
      -1,     9,    10,    11,    12,    13,    -1,    -1,    -1,    -1,
      18,    19,    20,    21,    -1,    70,    -1,    25,    73,    -1,
      75,    -1,    77,    31,    32,    33,    -1,    -1,    36,    -1,
      -1,    -1,    -1,    41,    42,    43,    -1,    45,    -1,     1,
      -1,     3,     4,     5,     6,     7,    -1,     9,    10,    11,
      12,    13,    -1,    -1,    -1,    -1,    18,    19,    20,    21,
      -1,    -1,    70,    25,    -1,    73,    -1,    75,    -1,    31,
      32,    33,    -1,    -1,    36,    -1,    -1,    -1,    -1,    41,
      42,    43,    -1,    45,    -1,    -1,    -1,     3,     4,     5,
       6,     7,    -1,     9,    10,    11,    12,    13,    -1,    -1,
      -1,    -1,    18,    19,    20,    21,    -1,    -1,    70,    25,
      -1,    73,    -1,    75,    -1,    31,    32,    33,    -1,    -1,
      36,    -1,    -1,    -1,    -1,    41,    42,    43,    -1,    45,
       3,     4,     5,     6,     7,    -1,    -1,    10,    11,    12,
      13,    14,    -1,    -1,    17,    -1,    -1,    -1,    -1,    -1,
      -1,    24,    25,    -1,    70,    -1,    29,    73,    -1,    75,
      -1,    77,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    45,    -1,    -1,    -1,    -1,    -1,    -1,    52,
      53,    54,    55,    56,    57,    58,    59,    60,    61,    62,
      63,    64,    65,    66,    -1,    -1,    -1,    -1,    -1,    -1,
      73,    -1,    75,    76,     3,     4,     5,     6,     7,    -1,
       9,    10,    11,    12,    13,    -1,    -1,    -1,    -1,    18,
      19,    20,    21,    -1,    -1,    -1,    25,    -1,    -1,    -1,
      -1,    -1,    31,    32,    33,    -1,    -1,    36,    -1,    -1,
      -1,    -1,    41,    42,    43,    -1,    45,     3,     4,     5,
       6,     7,    -1,    -1,    10,    11,    12,    13,    14,    -1,
      -1,    17,    -1,    -1,    -1,    -1,    22,    -1,    24,    25,
      -1,    70,    -1,    29,    73,    -1,    75,    76,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    45,
      -1,    -1,    -1,    -1,    -1,    -1,    52,    53,    54,    55,
      56,    57,    58,    59,    60,    61,    62,    63,    64,    -1,
      66,    -1,    -1,    -1,    -1,    -1,    -1,    73,    -1,    75,
       3,     4,     5,     6,     7,    -1,    -1,    10,    11,    12,
      13,    14,    -1,    -1,    17,    -1,    -1,    -1,    -1,    -1,
      -1,    24,    25,    -1,    -1,    -1,    29,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    39,    -1,    -1,    -1,
      -1,    -1,    45,    -1,    -1,    -1,    -1,    -1,    -1,    52,
      53,    54,    55,    56,    57,    58,    59,    60,    61,    62,
      63,    64,    -1,    66,    -1,    -1,    -1,    -1,    -1,    -1,
      73,    -1,    75,     3,     4,     5,     6,     7,    -1,    -1,
      10,    11,    12,    13,    14,    -1,    -1,    17,    -1,    -1,
      -1,    -1,    -1,    -1,    24,    25,    -1,    -1,    -1,    29,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    45,    -1,    -1,    -1,    -1,
      -1,    -1,    52,    53,    54,    55,    56,    57,    58,    59,
      60,    61,    62,    63,    64,    -1,    66,    -1,    -1,    -1,
      -1,    -1,    -1,    73,    74,    75,     3,     4,     5,     6,
       7,    -1,    -1,    10,    11,    12,    13,    14,    -1,    -1,
      17,    -1,    -1,    -1,    -1,    -1,    -1,    24,    25,    26,
      -1,    -1,    29,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    45,    -1,
      -1,    -1,    -1,    -1,    -1,    52,    53,    54,    55,    56,
      57,    58,    59,    60,    61,    62,    63,    64,    -1,    66,
      -1,    -1,    -1,    -1,    -1,    -1,    73,    -1,    75,     3,
       4,     5,     6,     7,    -1,    -1,    10,    11,    12,    13,
      14,    -1,    -1,    17,    -1,    -1,    -1,    -1,    -1,    -1,
      24,    25,    -1,    -1,    -1,    29,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    40,    -1,    -1,    -1,
      -1,    45,    -1,    -1,    -1,    -1,    -1,    -1,    52,    53,
      54,    55,    56,    57,    58,    59,    60,    61,    62,    63,
      64,    -1,    66,    -1,    -1,    -1,    -1,    -1,    -1,    73,
      -1,    75,     3,     4,     5,     6,     7,    -1,    -1,    10,
      11,    12,    13,    14,    -1,    -1,    17,    -1,    -1,    -1,
      -1,    -1,    -1,    24,    25,    -1,    -1,    -1,    29,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    45,    -1,    -1,    48,    -1,    -1,
      -1,    52,    53,    54,    55,    56,    57,    58,    59,    60,
      61,    62,    63,    64,    -1,    66,    -1,    -1,    -1,    -1,
      -1,    -1,    73,    -1,    75,     3,     4,     5,     6,     7,
      -1,    -1,    10,    11,    12,    13,    14,    -1,    -1,    17,
      -1,    -1,    -1,    -1,    -1,    -1,    24,    25,    -1,    -1,
      -1,    29,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    43,    -1,    45,    -1,    -1,
      -1,    -1,    -1,    -1,    52,    53,    54,    55,    56,    57,
      58,    59,    60,    61,    62,    63,    64,    -1,    66,    -1,
      -1,    -1,    -1,    -1,    -1,    73,    -1,    75,     3,     4,
       5,     6,     7,    -1,    -1,    10,    11,    12,    13,    14,
      -1,    -1,    17,    -1,    -1,    -1,    -1,    -1,    -1,    24,
      25,    -1,    -1,    -1,    29,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      45,    -1,    -1,    -1,    -1,    -1,    -1,    52,    53,    54,
      55,    56,    57,    58,    59,    60,    61,    62,    63,    64,
      -1,    66,    -1,    -1,    -1,    -1,    -1,    -1,    73,    -1,
      75,     3,     4,     5,     6,     7,    -1,    -1,    10,    11,
      12,    13,    -1,    -1,    -1,    17,    -1,    -1,    -1,    -1,
      -1,    -1,    24,    25,    -1,    -1,    -1,    29,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    45,    -1,    -1,    -1,    -1,    -1,    -1,
      52,    53,    54,    55,    56,    57,    58,    59,    60,    61,
      62,    63,    64,    -1,    66,    -1,    -1,    -1,    -1,    -1,
      -1,    73,    -1,    75,     3,     4,     5,     6,     7,    -1,
      -1,    10,    11,    12,    13,    -1,    -1,    -1,    17,    -1,
      -1,    -1,    -1,    -1,    -1,    24,    25,    -1,     3,     4,
       5,     6,     7,    -1,    -1,    10,    11,    12,    13,    -1,
      -1,    -1,    17,    -1,    -1,    -1,    45,    -1,    -1,    24,
      25,    -1,    -1,    52,    53,    54,    55,    56,    57,    58,
      59,    60,    61,    62,    63,    64,    -1,    66,    -1,    -1,
      45,    -1,    -1,    -1,    73,    -1,    75,     3,     4,     5,
       6,     7,    -1,     9,    10,    11,    12,    13,    -1,    -1,
      -1,    66,    18,    19,    20,    21,    -1,    -1,    73,    25,
      75,    -1,    -1,    -1,    -1,    31,    32,    33,    -1,    -1,
      36,    -1,    -1,    -1,    -1,    41,    42,    43,    -1,    45,
      -1,    -1,    -1,    -1,    50,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    70,    -1,    -1,    73,    74,    75,
       3,     4,     5,     6,     7,    -1,     9,    10,    11,    12,
      13,    -1,    15,    -1,    -1,    18,    19,    20,    21,    -1,
      -1,    -1,    25,    -1,    -1,    -1,    -1,    30,    31,    32,
      33,    -1,    -1,    36,    -1,    -1,    -1,    -1,    41,    42,
      43,    -1,    45,    -1,    -1,    -1,     3,     4,     5,     6,
       7,    -1,     9,    10,    11,    12,    13,    -1,    15,    -1,
      -1,    18,    19,    20,    21,    -1,    -1,    70,    25,    -1,
      73,    -1,    75,    30,    31,    32,    33,    -1,    -1,    36,
      -1,    -1,    -1,    -1,    41,    42,    43,    -1,    45,    -1,
      -1,    -1,     3,     4,     5,     6,     7,    -1,     9,    10,
      11,    12,    13,    -1,    -1,    -1,    -1,    18,    19,    20,
      21,    -1,    -1,    70,    25,    -1,    73,    -1,    75,    -1,
      31,    32,    33,    -1,    -1,    36,    -1,    -1,    -1,    -1,
      41,    42,    43,    -1,    45,    -1,    -1,    -1,    -1,    50,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    70,
      -1,    -1,    73,    -1,    75,     3,     4,     5,     6,     7,
      -1,     9,    10,    11,    12,    13,    -1,    -1,    -1,    -1,
      18,    19,    20,    21,    -1,    -1,    -1,    25,    -1,    -1,
      -1,    -1,    -1,    31,    32,    33,    -1,    -1,    36,    -1,
      -1,    -1,    -1,    41,    42,    43,    -1,    45,    -1,    -1,
      -1,     3,     4,     5,     6,     7,    -1,     9,    10,    11,
      12,    13,    -1,    -1,    -1,    -1,    18,    19,    20,    21,
      -1,    -1,    70,    25,    72,    73,    -1,    75,    -1,    31,
      32,    33,    -1,    -1,    36,    -1,    -1,    -1,    -1,    41,
      42,    43,    -1,    45,     3,     4,     5,     6,     7,    -1,
      -1,    10,    11,    12,    13,    -1,    -1,    -1,    17,    -1,
      -1,    -1,    -1,    -1,    -1,    24,    25,    -1,    70,    -1,
      -1,    73,    74,    75,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    45,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    54,    55,    56,    57,    58,
      59,    60,    61,    62,    63,    64,    -1,    66,    -1,    -1,
      -1,    -1,    -1,    -1,    73,    -1,    75,     3,     4,     5,
       6,     7,    -1,     9,    10,    11,    12,    13,    -1,    -1,
      -1,    -1,    18,    19,    20,    21,    -1,    -1,    -1,    25,
      -1,    -1,    -1,    -1,    -1,    31,    32,    33,    -1,    -1,
      36,    -1,    -1,    -1,    -1,    41,    42,    43,    -1,    45,
      -1,    -1,    -1,    -1,    50,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    70,    -1,    -1,    73,    -1,    75,
       3,     4,     5,     6,     7,    -1,     9,    10,    11,    12,
      13,    -1,    -1,    -1,    -1,    18,    19,    20,    21,    -1,
      -1,    -1,    25,    -1,    -1,    -1,    -1,    -1,    31,    32,
      33,    -1,    -1,    36,    -1,    -1,    -1,    -1,    41,    42,
      43,    -1,    45,    -1,    -1,    -1,     3,     4,     5,     6,
       7,    -1,     9,    10,    11,    12,    13,    -1,    -1,    -1,
      -1,    18,    19,    20,    21,    -1,    -1,    70,    25,    -1,
      73,    74,    75,    -1,    31,    32,    33,    -1,    -1,    36,
      -1,    -1,    -1,    -1,    41,    42,    43,    -1,    45,     3,
       4,     5,     6,     7,    -1,    -1,    10,    11,    12,    13,
      -1,    -1,    -1,    17,    -1,    -1,    -1,    -1,    -1,    -1,
      24,    25,    -1,    70,    -1,    -1,    73,    -1,    75,    -1,
       3,     4,     5,     6,     7,    -1,    -1,    10,    11,    12,
      13,    45,    -1,    -1,    17,    -1,    -1,    -1,    -1,    -1,
      -1,    24,    25,    -1,    -1,    -1,    60,    61,    62,    63,
      64,    -1,    66,    -1,    -1,    -1,    -1,    -1,    -1,    73,
      -1,    75,    45,    -1,    -1,    -1,    -1,    -1,    -1,    -1,
      -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    -1,    62,
      63,    64,    -1,    66,    -1,    -1,    -1,    -1,    -1,    -1,
      73,    -1,    75
};

/* YYSTOS[STATE-NUM] -- The symbol kind of the accessing symbol of
   state STATE-NUM.  */
static const yytype_int8 yystos[] =
{
       0,     1,     3,     4,     5,     6,     7,     9,    10,    11,
      12,    13,    18,    19,    20,    21,    25,    31,    32,    33,
      36,    41,    42,    43,    45,    70,    73,    75,    79,    80,
      81,    82,    83,    84,    85,    88,    89,    90,    91,    95,
      98,   101,     7,    25,    37,    38,    75,    77,    80,    87,
      94,     7,    25,    75,    86,    87,    25,    86,    80,    80,
       7,     8,    10,     7,     8,    10,     7,   102,    80,     7,
      80,    99,    80,    50,    74,    94,     7,    14,    18,    19,
      24,    52,    53,    54,    55,    56,    57,    58,    59,    60,
      61,    62,    63,    64,    66,    80,    83,    92,    93,    94,
       0,    14,    17,    24,    29,    52,    53,    54,    55,    56,
      57,    58,    59,    60,    61,    62,    63,    64,    66,    73,
      81,    30,    68,    71,    26,    24,    66,    72,    72,    72,
      94,     7,    94,    72,    65,    72,    23,    94,    23,    87,
      66,    72,    23,    23,    22,     7,    72,     7,    72,    72,
      39,    46,    47,    49,   100,    50,    94,    65,    74,    66,
      76,    76,     7,    25,    86,    76,    76,    76,    76,    76,
      76,    76,    76,    76,    76,    76,    76,    76,    76,    76,
      76,    71,    76,    65,    76,    65,    76,    80,    80,    80,
      80,    80,    80,    80,    80,    80,    80,    80,    80,    80,
      80,    80,    80,    80,    72,    80,    80,     3,     7,     1,
      80,    80,    87,     7,    15,    30,    80,    80,    80,    72,
      76,    76,    80,    80,    80,    83,    76,    83,    66,    72,
      75,    80,    83,    83,    50,    97,     7,    25,    50,    75,
     103,   104,   105,   106,   107,   105,    80,    80,    80,    74,
      50,    65,    74,    80,    72,    23,    23,     7,    92,    76,
      80,    17,    74,    72,    19,     7,    80,    72,    71,    71,
      75,    80,   105,    71,    71,    80,    96,    50,    44,    66,
      68,    72,   107,   104,   105,   106,    23,    65,    23,    50,
      65,    16,    26,    40,    48,    74,    50,    19,    83,    83,
      74,    80,    85,   103,   105,    15,    85,    80,    85,   105,
      76,    43,    23,    77,    96,   107,   106,     7,     3,    65,
      76,    65,   105,   106,   105,   107,   106,    80,    80,    74,
      25,    86,    76,    76,    74,    19,    76,    80,    80,    23,
      23,    76,    76,    23,    23,   103,    80,    80,    83,    83,
      76,    76
};

/* YYR1[RULE-NUM] -- Symbol kind of the left-hand side of rule RULE-NUM.  */
static const yytype_int8 yyr1[] =
{
       0,    78,    79,    79,    79,    80,    80,    80,    80,    80,
      80,    80,    80,    80,    80,    80,    80,    80,    80,    80,
      80,    80,    80,    80,    80,    80,    80,    80,    80,    80,
      80,    80,    80,    80,    80,    80,    80,    81,    81,    81,
      82,    82,    82,    82,    82,    82,    82,    82,    82,    82,
      82,    82,    82,    82,    82,    82,    82,    82,    82,    82,
      82,    82,    82,    82,    82,    82,    82,    82,    82,    82,
      82,    82,    82,    82,    82,    82,    82,    83,    83,    83,
      83,    84,    84,    84,    84,    84,    84,    84,    84,    84,
      84,    84,    84,    84,    84,    84,    84,    84,    84,    84,
      84,    85,    85,    85,    85,    86,    86,    86,    86,    86,
      86,    87,    87,    87,    87,    88,    88,    88,    89,    89,
      89,    90,    90,    90,    91,    92,    93,    93,    94,    94,
      95,    95,    95,    96,    96,    97,    97,    97,    98,    99,
      99,   100,   100,   101,   101,   101,   101,   102,   102,   103,
     103,   104,   104,   105,   105,   106,   106,   106,   106,   106,
     107,   107,   107,   107,   107,   107,   107,   107,   107
};

/* YYR2[RULE-NUM] -- Number of symbols on the right-hand side of rule RULE-NUM.  */
static const yytype_int8 yyr2[] =
{
       0,     2,     2,     1,     0,     1,     2,     3,     2,     3,
       3,     3,     3,     3,     3,     3,     3,     3,     3,     3,
       3,     3,     3,     3,     3,     3,     1,     1,     1,     2,
       2,     1,     6,     4,     5,     6,     4,     1,     3,     3,
       1,     1,     1,     1,     1,     1,     1,     1,     1,     1,
       1,     1,     1,     1,     1,     3,     6,     6,     9,     9,
       3,     3,     3,     3,     3,     3,     3,     3,     3,     3,
       3,     3,     3,     3,     3,     3,     3,     1,     3,     1,
       3,     4,     4,     6,     4,     4,     5,     4,     3,     1,
       6,     6,     2,     2,     2,     2,     2,     2,     6,     6,
       8,     5,     5,     5,     5,     1,     3,     5,     2,     4,
       6,     1,     3,     3,     1,     2,     3,     4,     4,     5,
       6,     3,     3,     4,     3,     3,     1,     3,     1,     3,
       4,     6,     4,     1,     3,     4,     5,     5,     3,     0,
       2,     1,     3,     4,     2,     4,     2,     2,     2,     3,
       3,     3,     3,     1,     1,     1,     2,     3,     1,     2,
       1,     3,     3,     3,     3,     4,     4,     1,     3
};


enum { YYENOMEM = -2 };

#define yyerrok         (yyerrstatus = 0)
#define yyclearin       (yychar = YYEMPTY)

#define YYACCEPT        goto yyacceptlab
#define YYABORT         goto yyabortlab
#define YYERROR         goto yyerrorlab
#define YYNOMEM         goto yyexhaustedlab


#define YYRECOVERING()  (!!yyerrstatus)

#define YYBACKUP(Token, Value)                                    \
  do                                                              \
    if (yychar == YYEMPTY)                                        \
      {                                                           \
        yychar = (Token);                                         \
        yylval = (Value);                                         \
        YYPOPSTACK (yylen);                                       \
        yystate = *yyssp;                                         \
        goto yybackup;                                            \
      }                                                           \
    else                                                          \
      {                                                           \
        yyerror (YY_("syntax error: cannot back up")); \
        YYERROR;                                                  \
      }                                                           \
  while (0)

/* Backward compatibility with an undocumented macro.
   Use YYerror or YYUNDEF. */
#define YYERRCODE YYUNDEF

/* YYLLOC_DEFAULT -- Set CURRENT to span from RHS[1] to RHS[N].
   If N is 0, then set CURRENT to the empty location which ends
   the previous symbol: RHS[0] (always defined).  */

#ifndef YYLLOC_DEFAULT
# define YYLLOC_DEFAULT(Current, Rhs, N)                                \
    do                                                                  \
      if (N)                                                            \
        {                                                               \
          (Current).first_line   = YYRHSLOC (Rhs, 1).first_line;        \
          (Current).first_column = YYRHSLOC (Rhs, 1).first_column;      \
          (Current).last_line    = YYRHSLOC (Rhs, N).last_line;         \
          (Current).last_column  = YYRHSLOC (Rhs, N).last_column;       \
        }                                                               \
      else                                                              \
        {                                                               \
          (Current).first_line   = (Current).last_line   =              \
            YYRHSLOC (Rhs, 0).last_line;                                \
          (Current).first_column = (Current).last_column =              \
            YYRHSLOC (Rhs, 0).last_column;                              \
        }                                                               \
    while (0)
#endif

#define YYRHSLOC(Rhs, K) ((Rhs)[K])


/* Enable debugging if requested.  */
#if YYDEBUG

# ifndef YYFPRINTF
#  include <stdio.h> /* INFRINGES ON USER NAME SPACE */
#  define YYFPRINTF fprintf
# endif

# define YYDPRINTF(Args)                        \
do {                                            \
  if (yydebug)                                  \
    YYFPRINTF Args;                             \
} while (0)


/* YYLOCATION_PRINT -- Print the location on the stream.
   This macro was not mandated originally: define only if we know
   we won't break user code: when these are the locations we know.  */

# ifndef YYLOCATION_PRINT

#  if defined YY_LOCATION_PRINT

   /* Temporary convenience wrapper in case some people defined the
      undocumented and private YY_LOCATION_PRINT macros.  */
#   define YYLOCATION_PRINT(File, Loc)  YY_LOCATION_PRINT(File, *(Loc))

#  elif defined YYLTYPE_IS_TRIVIAL && YYLTYPE_IS_TRIVIAL

/* Print *YYLOCP on YYO.  Private, do not rely on its existence. */

YY_ATTRIBUTE_UNUSED
static int
yy_location_print_ (FILE *yyo, YYLTYPE const * const yylocp)
{
  int res = 0;
  int end_col = 0 != yylocp->last_column ? yylocp->last_column - 1 : 0;
  if (0 <= yylocp->first_line)
    {
      res += YYFPRINTF (yyo, "%d", yylocp->first_line);
      if (0 <= yylocp->first_column)
        res += YYFPRINTF (yyo, ".%d", yylocp->first_column);
    }
  if (0 <= yylocp->last_line)
    {
      if (yylocp->first_line < yylocp->last_line)
        {
          res += YYFPRINTF (yyo, "-%d", yylocp->last_line);
          if (0 <= end_col)
            res += YYFPRINTF (yyo, ".%d", end_col);
        }
      else if (0 <= end_col && yylocp->first_column < end_col)
        res += YYFPRINTF (yyo, "-%d", end_col);
    }
  return res;
}

#   define YYLOCATION_PRINT  yy_location_print_

    /* Temporary convenience wrapper in case some people defined the
       undocumented and private YY_LOCATION_PRINT macros.  */
#   define YY_LOCATION_PRINT(File, Loc)  YYLOCATION_PRINT(File, &(Loc))

#  else

#   define YYLOCATION_PRINT(File, Loc) ((void) 0)
    /* Temporary convenience wrapper in case some people defined the
       undocumented and private YY_LOCATION_PRINT macros.  */
#   define YY_LOCATION_PRINT  YYLOCATION_PRINT

#  endif
# endif /* !defined YYLOCATION_PRINT */


# define YY_SYMBOL_PRINT(Title, Kind, Value, Location)                    \
do {                                                                      \
  if (yydebug)                                                            \
    {                                                                     \
      YYFPRINTF (stderr, "%s ", Title);                                   \
      yy_symbol_print (stderr,                                            \
                  Kind, Value, Location); \
      YYFPRINTF (stderr, "\n");                                           \
    }                                                                     \
} while (0)


/*-----------------------------------.
| Print this symbol's value on YYO.  |
`-----------------------------------*/

static void
yy_symbol_value_print (FILE *yyo,
                       yysymbol_kind_t yykind, YYSTYPE const * const yyvaluep, YYLTYPE const * const yylocationp)
{
  FILE *yyoutput = yyo;
  YY_USE (yyoutput);
  YY_USE (yylocationp);
  if (!yyvaluep)
    return;
  YY_IGNORE_MAYBE_UNINITIALIZED_BEGIN
  YY_USE (yykind);
  YY_IGNORE_MAYBE_UNINITIALIZED_END
}


/*---------------------------.
| Print this symbol on YYO.  |
`---------------------------*/

static void
yy_symbol_print (FILE *yyo,
                 yysymbol_kind_t yykind, YYSTYPE const * const yyvaluep, YYLTYPE const * const yylocationp)
{
  YYFPRINTF (yyo, "%s %s (",
             yykind < YYNTOKENS ? "token" : "nterm", yysymbol_name (yykind));

  YYLOCATION_PRINT (yyo, yylocationp);
  YYFPRINTF (yyo, ": ");
  yy_symbol_value_print (yyo, yykind, yyvaluep, yylocationp);
  YYFPRINTF (yyo, ")");
}

/*------------------------------------------------------------------.
| yy_stack_print -- Print the state stack from its BOTTOM up to its |
| TOP (included).                                                   |
`------------------------------------------------------------------*/

static void
yy_stack_print (yy_state_t *yybottom, yy_state_t *yytop)
{
  YYFPRINTF (stderr, "Stack now");
  for (; yybottom <= yytop; yybottom++)
    {
      int yybot = *yybottom;
      YYFPRINTF (stderr, " %d", yybot);
    }
  YYFPRINTF (stderr, "\n");
}

# define YY_STACK_PRINT(Bottom, Top)                            \
do {                                                            \
  if (yydebug)                                                  \
    yy_stack_print ((Bottom), (Top));                           \
} while (0)


/*------------------------------------------------.
| Report that the YYRULE is going to be reduced.  |
`------------------------------------------------*/

static void
yy_reduce_print (yy_state_t *yyssp, YYSTYPE *yyvsp, YYLTYPE *yylsp,
                 int yyrule)
{
  int yylno = yyrline[yyrule];
  int yynrhs = yyr2[yyrule];
  int yyi;
  YYFPRINTF (stderr, "Reducing stack by rule %d (line %d):\n",
             yyrule - 1, yylno);
  /* The symbols being reduced.  */
  for (yyi = 0; yyi < yynrhs; yyi++)
    {
      YYFPRINTF (stderr, "   $%d = ", yyi + 1);
      yy_symbol_print (stderr,
                       YY_ACCESSING_SYMBOL (+yyssp[yyi + 1 - yynrhs]),
                       &yyvsp[(yyi + 1) - (yynrhs)],
                       &(yylsp[(yyi + 1) - (yynrhs)]));
      YYFPRINTF (stderr, "\n");
    }
}

# define YY_REDUCE_PRINT(Rule)          \
do {                                    \
  if (yydebug)                          \
    yy_reduce_print (yyssp, yyvsp, yylsp, Rule); \
} while (0)

/* Nonzero means print parse trace.  It is left uninitialized so that
   multiple parsers can coexist.  */
int yydebug;
#else /* !YYDEBUG */
# define YYDPRINTF(Args) ((void) 0)
# define YY_SYMBOL_PRINT(Title, Kind, Value, Location)
# define YY_STACK_PRINT(Bottom, Top)
# define YY_REDUCE_PRINT(Rule)
#endif /* !YYDEBUG */


/* YYINITDEPTH -- initial size of the parser's stacks.  */
#ifndef YYINITDEPTH
# define YYINITDEPTH 200
#endif

/* YYMAXDEPTH -- maximum size the stacks can grow to (effective only
   if the built-in stack extension method is used).

   Do not make this value too large; the results are undefined if
   YYSTACK_ALLOC_MAXIMUM < YYSTACK_BYTES (YYMAXDEPTH)
   evaluated with infinite-precision integer arithmetic.  */

#ifndef YYMAXDEPTH
# define YYMAXDEPTH 10000
#endif






/*-----------------------------------------------.
| Release the memory associated to this symbol.  |
`-----------------------------------------------*/

static void
yydestruct (const char *yymsg,
            yysymbol_kind_t yykind, YYSTYPE *yyvaluep, YYLTYPE *yylocationp)
{
  YY_USE (yyvaluep);
  YY_USE (yylocationp);
  if (!yymsg)
    yymsg = "Deleting";
  YY_SYMBOL_PRINT (yymsg, yykind, yyvaluep, yylocationp);

  YY_IGNORE_MAYBE_UNINITIALIZED_BEGIN
  switch (yykind)
    {
    case YYSYMBOL_expr_sequence: /* expr_sequence  */
#line 145 "lang/parser.y"
            { if (pctx.error_mode == PARSE_RECOVER) { pctx.recovery_root = ((*yyvaluep).ast_node_ptr); } }
#line 1761 "lang/y.tab.c"
        break;

      default:
        break;
    }
  YY_IGNORE_MAYBE_UNINITIALIZED_END
}


/* Lookahead token kind.  */
int yychar;

/* The semantic value of the lookahead symbol.  */
YYSTYPE yylval;
/* Location data for the lookahead symbol.  */
YYLTYPE yylloc
# if defined YYLTYPE_IS_TRIVIAL && YYLTYPE_IS_TRIVIAL
  = { 1, 1, 1, 1 }
# endif
;
/* Number of syntax errors so far.  */
int yynerrs;




/*----------.
| yyparse.  |
`----------*/

int
yyparse (void)
{
    yy_state_fast_t yystate = 0;
    /* Number of tokens to shift before error messages enabled.  */
    int yyerrstatus = 0;

    /* Refer to the stacks through separate pointers, to allow yyoverflow
       to reallocate them elsewhere.  */

    /* Their size.  */
    YYPTRDIFF_T yystacksize = YYINITDEPTH;

    /* The state stack: array, bottom, top.  */
    yy_state_t yyssa[YYINITDEPTH];
    yy_state_t *yyss = yyssa;
    yy_state_t *yyssp = yyss;

    /* The semantic value stack: array, bottom, top.  */
    YYSTYPE yyvsa[YYINITDEPTH];
    YYSTYPE *yyvs = yyvsa;
    YYSTYPE *yyvsp = yyvs;

    /* The location stack: array, bottom, top.  */
    YYLTYPE yylsa[YYINITDEPTH];
    YYLTYPE *yyls = yylsa;
    YYLTYPE *yylsp = yyls;

  int yyn;
  /* The return value of yyparse.  */
  int yyresult;
  /* Lookahead symbol kind.  */
  yysymbol_kind_t yytoken = YYSYMBOL_YYEMPTY;
  /* The variables used to return semantic value and location from the
     action routines.  */
  YYSTYPE yyval;
  YYLTYPE yyloc;

  /* The locations where the error started and ended.  */
  YYLTYPE yyerror_range[3];



#define YYPOPSTACK(N)   (yyvsp -= (N), yyssp -= (N), yylsp -= (N))

  /* The number of symbols on the RHS of the reduced rule.
     Keep to zero when no symbol should be popped.  */
  int yylen = 0;

  YYDPRINTF ((stderr, "Starting parse\n"));

  yychar = YYEMPTY; /* Cause a token to be read.  */

  yylsp[0] = yylloc;
  goto yysetstate;


/*------------------------------------------------------------.
| yynewstate -- push a new state, which is found in yystate.  |
`------------------------------------------------------------*/
yynewstate:
  /* In all cases, when you get here, the value and location stacks
     have just been pushed.  So pushing a state here evens the stacks.  */
  yyssp++;


/*--------------------------------------------------------------------.
| yysetstate -- set current state (the top of the stack) to yystate.  |
`--------------------------------------------------------------------*/
yysetstate:
  YYDPRINTF ((stderr, "Entering state %d\n", yystate));
  YY_ASSERT (0 <= yystate && yystate < YYNSTATES);
  YY_IGNORE_USELESS_CAST_BEGIN
  *yyssp = YY_CAST (yy_state_t, yystate);
  YY_IGNORE_USELESS_CAST_END
  YY_STACK_PRINT (yyss, yyssp);

  if (yyss + yystacksize - 1 <= yyssp)
#if !defined yyoverflow && !defined YYSTACK_RELOCATE
    YYNOMEM;
#else
    {
      /* Get the current used size of the three stacks, in elements.  */
      YYPTRDIFF_T yysize = yyssp - yyss + 1;

# if defined yyoverflow
      {
        /* Give user a chance to reallocate the stack.  Use copies of
           these so that the &'s don't force the real ones into
           memory.  */
        yy_state_t *yyss1 = yyss;
        YYSTYPE *yyvs1 = yyvs;
        YYLTYPE *yyls1 = yyls;

        /* Each stack pointer address is followed by the size of the
           data in use in that stack, in bytes.  This used to be a
           conditional around just the two extra args, but that might
           be undefined if yyoverflow is a macro.  */
        yyoverflow (YY_("memory exhausted"),
                    &yyss1, yysize * YYSIZEOF (*yyssp),
                    &yyvs1, yysize * YYSIZEOF (*yyvsp),
                    &yyls1, yysize * YYSIZEOF (*yylsp),
                    &yystacksize);
        yyss = yyss1;
        yyvs = yyvs1;
        yyls = yyls1;
      }
# else /* defined YYSTACK_RELOCATE */
      /* Extend the stack our own way.  */
      if (YYMAXDEPTH <= yystacksize)
        YYNOMEM;
      yystacksize *= 2;
      if (YYMAXDEPTH < yystacksize)
        yystacksize = YYMAXDEPTH;

      {
        yy_state_t *yyss1 = yyss;
        union yyalloc *yyptr =
          YY_CAST (union yyalloc *,
                   YYSTACK_ALLOC (YY_CAST (YYSIZE_T, YYSTACK_BYTES (yystacksize))));
        if (! yyptr)
          YYNOMEM;
        YYSTACK_RELOCATE (yyss_alloc, yyss);
        YYSTACK_RELOCATE (yyvs_alloc, yyvs);
        YYSTACK_RELOCATE (yyls_alloc, yyls);
#  undef YYSTACK_RELOCATE
        if (yyss1 != yyssa)
          YYSTACK_FREE (yyss1);
      }
# endif

      yyssp = yyss + yysize - 1;
      yyvsp = yyvs + yysize - 1;
      yylsp = yyls + yysize - 1;

      YY_IGNORE_USELESS_CAST_BEGIN
      YYDPRINTF ((stderr, "Stack size increased to %ld\n",
                  YY_CAST (long, yystacksize)));
      YY_IGNORE_USELESS_CAST_END

      if (yyss + yystacksize - 1 <= yyssp)
        YYABORT;
    }
#endif /* !defined yyoverflow && !defined YYSTACK_RELOCATE */


  if (yystate == YYFINAL)
    YYACCEPT;

  goto yybackup;


/*-----------.
| yybackup.  |
`-----------*/
yybackup:
  /* Do appropriate processing given the current state.  Read a
     lookahead token if we need one and don't already have one.  */

  /* First try to decide what to do without reference to lookahead token.  */
  yyn = yypact[yystate];
  if (yypact_value_is_default (yyn))
    goto yydefault;

  /* Not known => get a lookahead token if don't already have one.  */

  /* YYCHAR is either empty, or end-of-input, or a valid lookahead.  */
  if (yychar == YYEMPTY)
    {
      YYDPRINTF ((stderr, "Reading a token\n"));
      yychar = yylex ();
    }

  if (yychar <= YYEOF)
    {
      yychar = YYEOF;
      yytoken = YYSYMBOL_YYEOF;
      YYDPRINTF ((stderr, "Now at end of input.\n"));
    }
  else if (yychar == YYerror)
    {
      /* The scanner already issued an error message, process directly
         to error recovery.  But do not keep the error token as
         lookahead, it is too special and may lead us to an endless
         loop in error recovery. */
      yychar = YYUNDEF;
      yytoken = YYSYMBOL_YYerror;
      yyerror_range[1] = yylloc;
      goto yyerrlab1;
    }
  else
    {
      yytoken = YYTRANSLATE (yychar);
      YY_SYMBOL_PRINT ("Next token is", yytoken, &yylval, &yylloc);
    }

  /* If the proper action on seeing token YYTOKEN is to reduce or to
     detect an error, take that action.  */
  yyn += yytoken;
  if (yyn < 0 || YYLAST < yyn || yycheck[yyn] != yytoken)
    goto yydefault;
  yyn = yytable[yyn];
  if (yyn <= 0)
    {
      if (yytable_value_is_error (yyn))
        goto yyerrlab;
      yyn = -yyn;
      goto yyreduce;
    }

  /* Count tokens shifted since error; after three, turn off error
     status.  */
  if (yyerrstatus)
    yyerrstatus--;

  /* Shift the lookahead token.  */
  YY_SYMBOL_PRINT ("Shifting", yytoken, &yylval, &yylloc);
  yystate = yyn;
  YY_IGNORE_MAYBE_UNINITIALIZED_BEGIN
  *++yyvsp = yylval;
  YY_IGNORE_MAYBE_UNINITIALIZED_END
  *++yylsp = yylloc;

  /* Discard the shifted token.  */
  yychar = YYEMPTY;
  goto yynewstate;


/*-----------------------------------------------------------.
| yydefault -- do the default action for the current state.  |
`-----------------------------------------------------------*/
yydefault:
  yyn = yydefact[yystate];
  if (yyn == 0)
    goto yyerrlab;
  goto yyreduce;


/*-----------------------------.
| yyreduce -- do a reduction.  |
`-----------------------------*/
yyreduce:
  /* yyn is the number of a rule to reduce with.  */
  yylen = yyr2[yyn];

  /* If YYLEN is nonzero, implement the default value of the action:
     '$$ = $1'.

     Otherwise, the following line sets YYVAL to garbage.
     This behavior is undocumented and Bison
     users should not rely upon it.  Assigning to YYVAL
     unconditionally makes the parser a bit smaller, and it avoids a
     GCC warning that YYVAL may be used uninitialized.  */
  yyval = yyvsp[1-yylen];

  /* Default location. */
  YYLLOC_DEFAULT (yyloc, (yylsp - yylen), yylen);
  yyerror_range[1] = yyloc;
  YY_REDUCE_PRINT (yyn);
  switch (yyn)
    {
  case 2: /* program: expr_sequence ';'  */
#line 151 "lang/parser.y"
                      { pctx.ast_root = parse_stmt_list(pctx.ast_root, (yyvsp[-1].ast_node_ptr)); }
#line 2056 "lang/y.tab.c"
    break;

  case 3: /* program: expr_sequence  */
#line 152 "lang/parser.y"
                      { pctx.ast_root = parse_stmt_list(pctx.ast_root, (yyvsp[0].ast_node_ptr)); }
#line 2062 "lang/y.tab.c"
    break;

  case 6: /* expr: YIELD expr  */
#line 159 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_yield((yyvsp[0].ast_node_ptr)); }
#line 2068 "lang/y.tab.c"
    break;

  case 7: /* expr: expr DOUBLE_AT expr  */
#line 160 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_application((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2074 "lang/y.tab.c"
    break;

  case 8: /* expr: expr atom_expr  */
#line 161 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_application((yyvsp[-1].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2080 "lang/y.tab.c"
    break;

  case 9: /* expr: expr '+' expr  */
#line 162 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_PLUS, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2086 "lang/y.tab.c"
    break;

  case 10: /* expr: expr '-' expr  */
#line 163 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_MINUS, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2092 "lang/y.tab.c"
    break;

  case 11: /* expr: expr '*' expr  */
#line 164 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_STAR, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2098 "lang/y.tab.c"
    break;

  case 12: /* expr: expr '/' expr  */
#line 165 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_SLASH, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2104 "lang/y.tab.c"
    break;

  case 13: /* expr: expr MODULO expr  */
#line 166 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_MODULO, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2110 "lang/y.tab.c"
    break;

  case 14: /* expr: expr '<' expr  */
#line 167 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_LT, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2116 "lang/y.tab.c"
    break;

  case 15: /* expr: expr '>' expr  */
#line 168 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_GT, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2122 "lang/y.tab.c"
    break;

  case 16: /* expr: expr DOUBLE_AMP expr  */
#line 169 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_DOUBLE_AMP, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2128 "lang/y.tab.c"
    break;

  case 17: /* expr: expr DOUBLE_PIPE expr  */
#line 170 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_DOUBLE_PIPE, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2134 "lang/y.tab.c"
    break;

  case 18: /* expr: expr GE expr  */
#line 171 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_GTE, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2140 "lang/y.tab.c"
    break;

  case 19: /* expr: expr LE expr  */
#line 172 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_LTE, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2146 "lang/y.tab.c"
    break;

  case 20: /* expr: expr NE expr  */
#line 173 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_NOT_EQUAL, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2152 "lang/y.tab.c"
    break;

  case 21: /* expr: expr EQ expr  */
#line 174 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_binop(TOKEN_EQUALITY, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2158 "lang/y.tab.c"
    break;

  case 22: /* expr: expr PIPE expr  */
#line 175 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_application((yyvsp[0].ast_node_ptr), (yyvsp[-2].ast_node_ptr)); }
#line 2164 "lang/y.tab.c"
    break;

  case 23: /* expr: expr ':' expr  */
#line 176 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_assoc((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2170 "lang/y.tab.c"
    break;

  case 24: /* expr: expr DOUBLE_DOT expr  */
#line 177 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_range_expression((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2176 "lang/y.tab.c"
    break;

  case 25: /* expr: expr DOUBLE_COLON expr  */
#line 178 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_list_prepend((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2182 "lang/y.tab.c"
    break;

  case 26: /* expr: let_binding  */
#line 179 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2188 "lang/y.tab.c"
    break;

  case 27: /* expr: match_expr  */
#line 180 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2194 "lang/y.tab.c"
    break;

  case 28: /* expr: type_decl  */
#line 181 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2200 "lang/y.tab.c"
    break;

  case 29: /* expr: THUNK expr  */
#line 182 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_thunk_expr((yyvsp[0].ast_node_ptr)); }
#line 2206 "lang/y.tab.c"
    break;

  case 30: /* expr: BANG expr  */
#line 183 "lang/parser.y"
                                       { (yyval.ast_node_ptr) = ast_application(ast_identifier((ObjString){"!", 1}), (yyvsp[0].ast_node_ptr)); }
#line 2212 "lang/y.tab.c"
    break;

  case 31: /* expr: IDENTIFIER_LIST  */
#line 184 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_typed_empty_list((yyvsp[0].vident)); }
#line 2218 "lang/y.tab.c"
    break;

  case 32: /* expr: FOR IDENTIFIER '=' expr IN expr  */
#line 185 "lang/parser.y"
                                      {
                                          Ast *let = ast_let(AST_ID_LOC((yyvsp[-4].vident), (yylsp[-4])), (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr));
                                          let->tag = AST_LOOP;
                                          (yyval.ast_node_ptr) = let;

                                      }
#line 2229 "lang/y.tab.c"
    break;

  case 33: /* expr: expr '[' expr ']'  */
#line 191 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = array_index_expression((yyvsp[-3].ast_node_ptr), (yyvsp[-1].ast_node_ptr));}
#line 2235 "lang/y.tab.c"
    break;

  case 34: /* expr: expr '[' expr DOUBLE_DOT ']'  */
#line 192 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = array_offset_expression((yyvsp[-4].ast_node_ptr), (yyvsp[-2].ast_node_ptr));}
#line 2241 "lang/y.tab.c"
    break;

  case 35: /* expr: expr '[' expr DOUBLE_DOT expr ']'  */
#line 193 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = array_range_expression((yyvsp[-5].ast_node_ptr), (yyvsp[-3].ast_node_ptr), (yyvsp[-1].ast_node_ptr));}
#line 2247 "lang/y.tab.c"
    break;

  case 36: /* expr: expr ':' '=' expr  */
#line 194 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_assignment((yyvsp[-3].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2253 "lang/y.tab.c"
    break;

  case 38: /* atom_expr: atom_expr '.' IDENTIFIER  */
#line 199 "lang/parser.y"
                                      {
                                        Ast *member = ast_identifier((yyvsp[0].vident));
                                        SET_AST_LOC(member, (yylsp[0]));
                                        (yyval.ast_node_ptr) = ast_record_access((yyvsp[-2].ast_node_ptr), member);
                                        SET_AST_LOC((yyval.ast_node_ptr), (yyloc));
                                      }
#line 2264 "lang/y.tab.c"
    break;

  case 39: /* atom_expr: atom_expr AT INTEGER  */
#line 206 "lang/parser.y"
                                 {
                                        // Ast *member = ast_identifier($3);
                                        Ast *member = AST_CONST(AST_INT, (yyvsp[0].vint));
                                        SET_AST_LOC(member, (yylsp[0]));
                                        (yyval.ast_node_ptr) = ast_record_access((yyvsp[-2].ast_node_ptr), member);
                                        SET_AST_LOC((yyval.ast_node_ptr), (yyloc));
                                      }
#line 2276 "lang/y.tab.c"
    break;

  case 40: /* simple_expr: INTEGER  */
#line 216 "lang/parser.y"
                          { (yyval.ast_node_ptr) = AST_CONST(AST_INT, (yyvsp[0].vint)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2282 "lang/y.tab.c"
    break;

  case 41: /* simple_expr: UINT64  */
#line 217 "lang/parser.y"
                          { (yyval.ast_node_ptr) = AST_CONST(AST_UINT64, (yyvsp[0].vint64)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2288 "lang/y.tab.c"
    break;

  case 42: /* simple_expr: DOUBLE  */
#line 218 "lang/parser.y"
                          { (yyval.ast_node_ptr) = AST_CONST(AST_DOUBLE, (yyvsp[0].vdouble)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2294 "lang/y.tab.c"
    break;

  case 43: /* simple_expr: FLOAT  */
#line 219 "lang/parser.y"
                          { (yyval.ast_node_ptr) = AST_CONST(AST_FLOAT, (yyvsp[0].vfloat)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2300 "lang/y.tab.c"
    break;

  case 44: /* simple_expr: TOK_STRING  */
#line 220 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_string((yyvsp[0].vstr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2306 "lang/y.tab.c"
    break;

  case 45: /* simple_expr: TRUE  */
#line 221 "lang/parser.y"
                          { (yyval.ast_node_ptr) = AST_CONST(AST_BOOL, true); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2312 "lang/y.tab.c"
    break;

  case 46: /* simple_expr: FALSE  */
#line 222 "lang/parser.y"
                          { (yyval.ast_node_ptr) = AST_CONST(AST_BOOL, false); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2318 "lang/y.tab.c"
    break;

  case 47: /* simple_expr: IDENTIFIER  */
#line 223 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((yyvsp[0].vident)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2324 "lang/y.tab.c"
    break;

  case 48: /* simple_expr: TOK_VOID  */
#line 224 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_void(); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2330 "lang/y.tab.c"
    break;

  case 49: /* simple_expr: list  */
#line 225 "lang/parser.y"
                          { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2336 "lang/y.tab.c"
    break;

  case 50: /* simple_expr: array  */
#line 226 "lang/parser.y"
                          { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2342 "lang/y.tab.c"
    break;

  case 51: /* simple_expr: named_tuple  */
#line 227 "lang/parser.y"
                          { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2348 "lang/y.tab.c"
    break;

  case 52: /* simple_expr: tuple  */
#line 228 "lang/parser.y"
                          { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2354 "lang/y.tab.c"
    break;

  case 53: /* simple_expr: fstring  */
#line 229 "lang/parser.y"
                          { (yyval.ast_node_ptr) = parse_fstring_expr((yyvsp[0].ast_node_ptr)); }
#line 2360 "lang/y.tab.c"
    break;

  case 54: /* simple_expr: TOK_CHAR  */
#line 230 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_char((yyvsp[0].vchar)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2366 "lang/y.tab.c"
    break;

  case 55: /* simple_expr: '(' expr_sequence ')'  */
#line 231 "lang/parser.y"
                          { (yyval.ast_node_ptr) = (yyvsp[-1].ast_node_ptr); SET_AST_PARENS((yyval.ast_node_ptr), (yyloc)); }
#line 2372 "lang/y.tab.c"
    break;

  case 56: /* simple_expr: '(' FN lambda_args ARROW expr_sequence ')'  */
#line 232 "lang/parser.y"
                                               { (yyval.ast_node_ptr) = ast_lambda((yyvsp[-3].ast_node_ptr), (yyvsp[-1].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); SET_AST_PARENS((yyval.ast_node_ptr), (yyloc)); }
#line 2378 "lang/y.tab.c"
    break;

  case 57: /* simple_expr: '(' FN TOK_VOID ARROW expr_sequence ')'  */
#line 233 "lang/parser.y"
                                               { (yyval.ast_node_ptr) = ast_void_lambda((yyvsp[-1].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); SET_AST_PARENS((yyval.ast_node_ptr), (yyloc)); }
#line 2384 "lang/y.tab.c"
    break;

  case 58: /* simple_expr: '(' LET IDENTIFIER '=' FN lambda_args ARROW expr_sequence ')'  */
#line 235 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_let(AST_ID_LOC((yyvsp[-6].vident), (yylsp[-6])), ast_lambda((yyvsp[-3].ast_node_ptr), (yyvsp[-1].ast_node_ptr)), NULL); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); SET_AST_PARENS((yyval.ast_node_ptr), (yyloc)); }
#line 2390 "lang/y.tab.c"
    break;

  case 59: /* simple_expr: '(' LET IDENTIFIER '=' FN TOK_VOID ARROW expr_sequence ')'  */
#line 237 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_let(AST_ID_LOC((yyvsp[-6].vident), (yylsp[-6])), ast_void_lambda((yyvsp[-1].ast_node_ptr)), NULL); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); SET_AST_PARENS((yyval.ast_node_ptr), (yyloc)); }
#line 2396 "lang/y.tab.c"
    break;

  case 60: /* simple_expr: '(' '+' ')'  */
#line 238 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"+", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2402 "lang/y.tab.c"
    break;

  case 61: /* simple_expr: '(' '-' ')'  */
#line 239 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"-", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2408 "lang/y.tab.c"
    break;

  case 62: /* simple_expr: '(' '*' ')'  */
#line 240 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"*", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2414 "lang/y.tab.c"
    break;

  case 63: /* simple_expr: '(' '/' ')'  */
#line 241 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"/", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2420 "lang/y.tab.c"
    break;

  case 64: /* simple_expr: '(' MODULO ')'  */
#line 242 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"%", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2426 "lang/y.tab.c"
    break;

  case 65: /* simple_expr: '(' '<' ')'  */
#line 243 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"<", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2432 "lang/y.tab.c"
    break;

  case 66: /* simple_expr: '(' '>' ')'  */
#line 244 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){">", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2438 "lang/y.tab.c"
    break;

  case 67: /* simple_expr: '(' DOUBLE_AMP ')'  */
#line 245 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"&&", 2}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2444 "lang/y.tab.c"
    break;

  case 68: /* simple_expr: '(' DOUBLE_PIPE ')'  */
#line 246 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"||", 2}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2450 "lang/y.tab.c"
    break;

  case 69: /* simple_expr: '(' GE ')'  */
#line 247 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){">=", 2}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2456 "lang/y.tab.c"
    break;

  case 70: /* simple_expr: '(' LE ')'  */
#line 248 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"<=", 2}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2462 "lang/y.tab.c"
    break;

  case 71: /* simple_expr: '(' NE ')'  */
#line 249 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"!=", 2}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2468 "lang/y.tab.c"
    break;

  case 72: /* simple_expr: '(' EQ ')'  */
#line 250 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"==", 2}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2474 "lang/y.tab.c"
    break;

  case 73: /* simple_expr: '(' PIPE ')'  */
#line 251 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"|", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2480 "lang/y.tab.c"
    break;

  case 74: /* simple_expr: '(' ':' ')'  */
#line 252 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){":", 1}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2486 "lang/y.tab.c"
    break;

  case 75: /* simple_expr: '(' DOUBLE_COLON ')'  */
#line 253 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_identifier((ObjString){"::", 2}); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2492 "lang/y.tab.c"
    break;

  case 76: /* simple_expr: '(' IDENTIFIER ')'  */
#line 254 "lang/parser.y"
                                  { (yyval.ast_node_ptr) = ast_identifier((yyvsp[-1].vident)); SET_AST_LOC((yyval.ast_node_ptr), (yylsp[-1])); SET_AST_PARENS((yyval.ast_node_ptr), (yyloc)); }
#line 2498 "lang/y.tab.c"
    break;

  case 77: /* expr_sequence: expr  */
#line 259 "lang/parser.y"
                                { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2504 "lang/y.tab.c"
    break;

  case 78: /* expr_sequence: expr_sequence ';' expr  */
#line 260 "lang/parser.y"
                                { (yyval.ast_node_ptr) = parse_stmt_list((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2510 "lang/y.tab.c"
    break;

  case 79: /* expr_sequence: error  */
#line 262 "lang/parser.y"
                               {
                                  if (pctx.error_mode != PARSE_RECOVER) { YYABORT; }
                                  (yyval.ast_node_ptr) = ast_void();
                                }
#line 2519 "lang/y.tab.c"
    break;

  case 80: /* expr_sequence: expr_sequence ';' error  */
#line 266 "lang/parser.y"
                                {
                                  if (pctx.error_mode != PARSE_RECOVER) { YYABORT; }
                                  (yyval.ast_node_ptr) = (yyvsp[-2].ast_node_ptr);
                                }
#line 2528 "lang/y.tab.c"
    break;

  case 81: /* let_binding: LET TEST_ID '=' expr  */
#line 273 "lang/parser.y"
                                    {
                                      (yyval.ast_node_ptr) = ast_test_module((yyvsp[0].ast_node_ptr));
                                      SET_AST_LOC((yyval.ast_node_ptr), (yyloc));
                                      // Normal compilation replaces test modules with void.
                                      if ((yyval.ast_node_ptr)->tag == AST_LET) {
                                        SET_AST_LOC((yyval.ast_node_ptr)->data.AST_LET.binding, (yylsp[-2]));
                                      }
                                    }
#line 2541 "lang/y.tab.c"
    break;

  case 82: /* let_binding: LET IDENTIFIER '=' expr  */
#line 281 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_let(AST_ID_LOC((yyvsp[-2].vident), (yylsp[-2])), (yyvsp[0].ast_node_ptr), NULL); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2547 "lang/y.tab.c"
    break;

  case 83: /* let_binding: LET IDENTIFIER '=' EXTERN FN fn_signature  */
#line 283 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_let(AST_ID_LOC((yyvsp[-4].vident), (yylsp[-4])), ast_extern_fn((yyvsp[-4].vident), (yyvsp[0].ast_node_ptr)), NULL); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2553 "lang/y.tab.c"
    break;

  case 84: /* let_binding: LET lambda_arg '=' expr  */
#line 285 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_let((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr), NULL); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2559 "lang/y.tab.c"
    break;

  case 85: /* let_binding: LET expr_list '=' expr  */
#line 287 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_let(ast_tuple((yyvsp[-2].ast_node_ptr)), (yyvsp[0].ast_node_ptr), NULL); SET_AST_LOC((yyval.ast_node_ptr), (yyloc));}
#line 2565 "lang/y.tab.c"
    break;

  case 86: /* let_binding: LET MUT expr_list '=' expr  */
#line 289 "lang/parser.y"
                                    { Ast *let = ast_let(ast_tuple((yyvsp[-2].ast_node_ptr)), (yyvsp[0].ast_node_ptr), NULL);
                                      let->data.AST_LET.is_mut = true;
                                      SET_AST_LOC(let, (yyloc));
                                      (yyval.ast_node_ptr) = let;
                                    }
#line 2575 "lang/y.tab.c"
    break;

  case 87: /* let_binding: LET TOK_VOID '=' expr  */
#line 298 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2581 "lang/y.tab.c"
    break;

  case 88: /* let_binding: let_binding IN expr  */
#line 299 "lang/parser.y"
                                    {
                                      Ast *let = (yyvsp[-2].ast_node_ptr);
                                      let->data.AST_LET.in_expr = (yyvsp[0].ast_node_ptr);
                                      SET_AST_LOC(let, (yyloc));
                                      (yyval.ast_node_ptr) = let;
                                    }
#line 2592 "lang/y.tab.c"
    break;

  case 89: /* let_binding: lambda_expr  */
#line 305 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 2598 "lang/y.tab.c"
    break;

  case 90: /* let_binding: LET '(' IDENTIFIER ')' '=' lambda_expr  */
#line 308 "lang/parser.y"
                                    {
                                      Ast *id = AST_ID_LOC((yyvsp[-3].vident), (yylsp[-3]));
                                      add_custom_binop(id->data.AST_IDENTIFIER.value);
                                      (yyval.ast_node_ptr) = ast_let(id, (yyvsp[0].ast_node_ptr), NULL);
                                      SET_AST_LOC((yyval.ast_node_ptr), (yyloc));
                                    }
#line 2609 "lang/y.tab.c"
    break;

  case 91: /* let_binding: LET '(' IDENTIFIER ')' '=' expr  */
#line 316 "lang/parser.y"
                                    {
                                      Ast *id = AST_ID_LOC((yyvsp[-3].vident), (yylsp[-3]));
                                      add_custom_binop(id->data.AST_IDENTIFIER.value);
                                      (yyval.ast_node_ptr) = ast_let(id, (yyvsp[0].ast_node_ptr), NULL);
                                      SET_AST_LOC((yyval.ast_node_ptr), (yyloc));
                                    }
#line 2620 "lang/y.tab.c"
    break;

  case 92: /* let_binding: IMPORT PATH_IDENTIFIER  */
#line 326 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_import_stmt((yyvsp[0].vident), false); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2626 "lang/y.tab.c"
    break;

  case 93: /* let_binding: OPEN PATH_IDENTIFIER  */
#line 327 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_import_stmt((yyvsp[0].vident), true); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2632 "lang/y.tab.c"
    break;

  case 94: /* let_binding: IMPORT IDENTIFIER  */
#line 328 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_import_stmt((yyvsp[0].vident), false); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2638 "lang/y.tab.c"
    break;

  case 95: /* let_binding: OPEN IDENTIFIER  */
#line 329 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = ast_import_stmt((yyvsp[0].vident), true); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2644 "lang/y.tab.c"
    break;

  case 96: /* let_binding: IMPORT TOK_STRING  */
#line 330 "lang/parser.y"
                                            { (yyval.ast_node_ptr) = ast_import_from_uri((yyvsp[0].vstr), false); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2650 "lang/y.tab.c"
    break;

  case 97: /* let_binding: OPEN TOK_STRING  */
#line 331 "lang/parser.y"
                                             { (yyval.ast_node_ptr) = ast_import_from_uri((yyvsp[0].vstr), true); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2656 "lang/y.tab.c"
    break;

  case 98: /* let_binding: LET IDENTIFIER ':' IDENTIFIER '=' lambda_expr  */
#line 332 "lang/parser.y"
                                                  { (yyval.ast_node_ptr) = ast_trait_impl((yyvsp[-2].vident), (yyvsp[-4].vident), (yyvsp[0].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2662 "lang/y.tab.c"
    break;

  case 99: /* let_binding: LET IDENTIFIER '=' AT IDENTIFIER lambda_expr  */
#line 333 "lang/parser.y"
                                                  { (yyval.ast_node_ptr) = ast_decorated_lambda((yyvsp[-1].vident), (yyvsp[-4].vident), (yyvsp[0].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); SET_AST_LOC((yyval.ast_node_ptr)->data.AST_LET.binding, (yylsp[-4])); SET_AST_LOC((yyval.ast_node_ptr)->data.AST_LET.expr->data.AST_APPLICATION.function, (yylsp[-1])); }
#line 2668 "lang/y.tab.c"
    break;

  case 100: /* let_binding: LET IDENTIFIER '=' AT IDENTIFIER EXTERN FN fn_signature  */
#line 334 "lang/parser.y"
                                                             { (yyval.ast_node_ptr) = ast_decorated_signature((yyvsp[-3].vident), (yyvsp[-6].vident), (yyvsp[0].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); SET_AST_LOC((yyval.ast_node_ptr)->data.AST_LET.binding, (yylsp[-6])); SET_AST_LOC((yyval.ast_node_ptr)->data.AST_LET.expr->data.AST_APPLICATION.function, (yylsp[-3])); }
#line 2674 "lang/y.tab.c"
    break;

  case 101: /* lambda_expr: FN lambda_args ARROW expr_sequence ';'  */
#line 340 "lang/parser.y"
                                                { (yyval.ast_node_ptr) = ast_lambda((yyvsp[-3].ast_node_ptr), (yyvsp[-1].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2680 "lang/y.tab.c"
    break;

  case 102: /* lambda_expr: FN TOK_VOID ARROW expr_sequence ';'  */
#line 341 "lang/parser.y"
                                                { (yyval.ast_node_ptr) = ast_void_lambda((yyvsp[-1].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2686 "lang/y.tab.c"
    break;

  case 103: /* lambda_expr: MODULE lambda_args ARROW expr_sequence ';'  */
#line 342 "lang/parser.y"
                                              { (yyval.ast_node_ptr) = ast_module(ast_lambda((yyvsp[-3].ast_node_ptr), (yyvsp[-1].ast_node_ptr))); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2692 "lang/y.tab.c"
    break;

  case 104: /* lambda_expr: MODULE TOK_VOID ARROW expr_sequence ';'  */
#line 343 "lang/parser.y"
                                              { (yyval.ast_node_ptr) = ast_module(ast_lambda(NULL, (yyvsp[-1].ast_node_ptr))); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2698 "lang/y.tab.c"
    break;

  case 105: /* lambda_args: lambda_arg  */
#line 350 "lang/parser.y"
                                                 { (yyval.ast_node_ptr) = ast_arg_list((yyvsp[0].ast_node_ptr), NULL); }
#line 2704 "lang/y.tab.c"
    break;

  case 106: /* lambda_args: lambda_arg '=' expr  */
#line 351 "lang/parser.y"
                                                 { (yyval.ast_node_ptr) = ast_arg_list(ast_let((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr), NULL), NULL); }
#line 2710 "lang/y.tab.c"
    break;

  case 107: /* lambda_args: lambda_arg ':' '(' type_expr ')'  */
#line 352 "lang/parser.y"
                                                 { (yyval.ast_node_ptr) = ast_arg_list((yyvsp[-4].ast_node_ptr), (yyvsp[-1].ast_node_ptr)); }
#line 2716 "lang/y.tab.c"
    break;

  case 108: /* lambda_args: lambda_args lambda_arg  */
#line 353 "lang/parser.y"
                                                 { (yyval.ast_node_ptr) = ast_arg_list_push((yyvsp[-1].ast_node_ptr), (yyvsp[0].ast_node_ptr), NULL); }
#line 2722 "lang/y.tab.c"
    break;

  case 109: /* lambda_args: lambda_args lambda_arg '=' expr  */
#line 354 "lang/parser.y"
                                                 { (yyval.ast_node_ptr) = ast_arg_list_push((yyvsp[-3].ast_node_ptr), ast_let((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr), NULL), NULL); }
#line 2728 "lang/y.tab.c"
    break;

  case 110: /* lambda_args: lambda_args lambda_arg ':' '(' type_expr ')'  */
#line 355 "lang/parser.y"
                                                 { (yyval.ast_node_ptr) = ast_arg_list_push((yyvsp[-5].ast_node_ptr), (yyvsp[-4].ast_node_ptr), (yyvsp[-1].ast_node_ptr)); }
#line 2734 "lang/y.tab.c"
    break;

  case 111: /* lambda_arg: IDENTIFIER  */
#line 359 "lang/parser.y"
                            { (yyval.ast_node_ptr) = ast_identifier((yyvsp[0].vident)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2740 "lang/y.tab.c"
    break;

  case 112: /* lambda_arg: '(' expr_list ')'  */
#line 360 "lang/parser.y"
                            { (yyval.ast_node_ptr) = ast_tuple((yyvsp[-1].ast_node_ptr)); }
#line 2746 "lang/y.tab.c"
    break;

  case 113: /* lambda_arg: IDENTIFIER DOUBLE_COLON lambda_arg  */
#line 361 "lang/parser.y"
                                        { (yyval.ast_node_ptr) = ast_list_prepend(AST_ID_LOC((yyvsp[-2].vident), (yylsp[-2])), (yyvsp[0].ast_node_ptr)); }
#line 2752 "lang/y.tab.c"
    break;

  case 114: /* lambda_arg: '_'  */
#line 362 "lang/parser.y"
                                      { (yyval.ast_node_ptr) = Ast_new(AST_PLACEHOLDER_ID); }
#line 2758 "lang/y.tab.c"
    break;

  case 115: /* list: '[' ']'  */
#line 367 "lang/parser.y"
                            { (yyval.ast_node_ptr) = ast_empty_list(); }
#line 2764 "lang/y.tab.c"
    break;

  case 116: /* list: '[' expr_list ']'  */
#line 368 "lang/parser.y"
                            { (yyval.ast_node_ptr) = (yyvsp[-1].ast_node_ptr); }
#line 2770 "lang/y.tab.c"
    break;

  case 117: /* list: '[' expr_list ',' ']'  */
#line 369 "lang/parser.y"
                            { (yyval.ast_node_ptr) = (yyvsp[-2].ast_node_ptr); }
#line 2776 "lang/y.tab.c"
    break;

  case 118: /* array: '[' '|' '|' ']'  */
#line 373 "lang/parser.y"
                                  { (yyval.ast_node_ptr) = ast_empty_array(); }
#line 2782 "lang/y.tab.c"
    break;

  case 119: /* array: '[' '|' expr_list '|' ']'  */
#line 374 "lang/parser.y"
                                  { (yyval.ast_node_ptr) = ast_list_to_array((yyvsp[-2].ast_node_ptr)); }
#line 2788 "lang/y.tab.c"
    break;

  case 120: /* array: '[' '|' expr_list ',' '|' ']'  */
#line 375 "lang/parser.y"
                                  { (yyval.ast_node_ptr) = ast_list_to_array((yyvsp[-3].ast_node_ptr)); }
#line 2794 "lang/y.tab.c"
    break;

  case 121: /* tuple: '(' expr ')'  */
#line 380 "lang/parser.y"
                          { (yyval.ast_node_ptr) = (yyvsp[-1].ast_node_ptr); SET_AST_PARENS((yyval.ast_node_ptr), (yyloc)); }
#line 2800 "lang/y.tab.c"
    break;

  case 122: /* tuple: '(' expr_list ')'  */
#line 381 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_tuple((yyvsp[-1].ast_node_ptr)); }
#line 2806 "lang/y.tab.c"
    break;

  case 123: /* tuple: '(' expr_list ',' ')'  */
#line 382 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_tuple((yyvsp[-2].ast_node_ptr)); }
#line 2812 "lang/y.tab.c"
    break;

  case 124: /* named_tuple: '(' named_expr_list ')'  */
#line 386 "lang/parser.y"
                            { (yyval.ast_node_ptr) = ast_tuple((yyvsp[-1].ast_node_ptr)); }
#line 2818 "lang/y.tab.c"
    break;

  case 125: /* named_expr: IDENTIFIER ':' expr  */
#line 390 "lang/parser.y"
                        { (yyval.ast_node_ptr) = ast_assoc(AST_ID_LOC((yyvsp[-2].vident), (yylsp[-2])), (yyvsp[0].ast_node_ptr)); }
#line 2824 "lang/y.tab.c"
    break;

  case 126: /* named_expr_list: named_expr  */
#line 394 "lang/parser.y"
               { (yyval.ast_node_ptr) = ast_list((yyvsp[0].ast_node_ptr)); }
#line 2830 "lang/y.tab.c"
    break;

  case 127: /* named_expr_list: named_expr_list ',' named_expr  */
#line 395 "lang/parser.y"
                                   { (yyval.ast_node_ptr) = ast_list_push((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2836 "lang/y.tab.c"
    break;

  case 128: /* expr_list: expr  */
#line 399 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_list((yyvsp[0].ast_node_ptr)); }
#line 2842 "lang/y.tab.c"
    break;

  case 129: /* expr_list: expr_list ',' expr  */
#line 400 "lang/parser.y"
                          { (yyval.ast_node_ptr) = ast_list_push((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2848 "lang/y.tab.c"
    break;

  case 130: /* match_expr: MATCH expr WITH match_branches  */
#line 404 "lang/parser.y"
                                   { (yyval.ast_node_ptr) = ast_match((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc)); }
#line 2854 "lang/y.tab.c"
    break;

  case 131: /* match_expr: IF expr THEN expr ELSE expr  */
#line 405 "lang/parser.y"
                                 { (yyval.ast_node_ptr) = ast_if_else((yyvsp[-4].ast_node_ptr), (yyvsp[-2].ast_node_ptr) ,(yyvsp[0].ast_node_ptr)); SET_AST_LOC((yyval.ast_node_ptr), (yyloc));}
#line 2860 "lang/y.tab.c"
    break;

  case 132: /* match_expr: IF expr THEN expr  */
#line 406 "lang/parser.y"
                                 { (yyval.ast_node_ptr) = ast_if_else((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr), NULL); SET_AST_LOC((yyval.ast_node_ptr), (yyloc));}
#line 2866 "lang/y.tab.c"
    break;

  case 133: /* match_test_clause: expr  */
#line 410 "lang/parser.y"
         {(yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr);}
#line 2872 "lang/y.tab.c"
    break;

  case 134: /* match_test_clause: expr IF expr  */
#line 411 "lang/parser.y"
                 { (yyval.ast_node_ptr) = ast_match_guard_clause((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr));}
#line 2878 "lang/y.tab.c"
    break;

  case 135: /* match_branches: '|' match_test_clause ARROW expr  */
#line 414 "lang/parser.y"
                                                                           {(yyval.ast_node_ptr) = ast_match_branches(NULL, (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr));}
#line 2884 "lang/y.tab.c"
    break;

  case 136: /* match_branches: match_branches '|' match_test_clause ARROW expr  */
#line 415 "lang/parser.y"
                                                                           {(yyval.ast_node_ptr) = ast_match_branches((yyvsp[-4].ast_node_ptr), (yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr));}
#line 2890 "lang/y.tab.c"
    break;

  case 137: /* match_branches: match_branches '|' '_' ARROW expr  */
#line 416 "lang/parser.y"
                                                              {(yyval.ast_node_ptr) = ast_match_branches((yyvsp[-4].ast_node_ptr), Ast_new(AST_PLACEHOLDER_ID), (yyvsp[0].ast_node_ptr));}
#line 2896 "lang/y.tab.c"
    break;

  case 138: /* fstring: FSTRING_START fstring_parts FSTRING_END  */
#line 419 "lang/parser.y"
                                                 { (yyval.ast_node_ptr) = (yyvsp[-1].ast_node_ptr); }
#line 2902 "lang/y.tab.c"
    break;

  case 139: /* fstring_parts: %empty  */
#line 423 "lang/parser.y"
                                { (yyval.ast_node_ptr) = ast_empty_list(); }
#line 2908 "lang/y.tab.c"
    break;

  case 140: /* fstring_parts: fstring_parts fstring_part  */
#line 424 "lang/parser.y"
                                { (yyval.ast_node_ptr) = ast_list_push((yyvsp[-1].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 2914 "lang/y.tab.c"
    break;

  case 141: /* fstring_part: FSTRING_TEXT  */
#line 428 "lang/parser.y"
                                                  { (yyval.ast_node_ptr) = ast_string((yyvsp[0].vstr)); }
#line 2920 "lang/y.tab.c"
    break;

  case 142: /* fstring_part: FSTRING_INTERP_START expr FSTRING_INTERP_END  */
#line 429 "lang/parser.y"
                                                  { (yyval.ast_node_ptr) = (yyvsp[-1].ast_node_ptr); }
#line 2926 "lang/y.tab.c"
    break;

  case 143: /* type_decl: TYPE IDENTIFIER '=' type_expr  */
#line 433 "lang/parser.y"
                                  {
                                    Ast *type_decl = ast_let(AST_ID_LOC((yyvsp[-2].vident), (yylsp[-2])), (yyvsp[0].ast_node_ptr), NULL);
                                    type_decl->tag = AST_TYPE_DECL;
                                    SET_AST_LOC(type_decl, (yyloc));
                                    (yyval.ast_node_ptr) = type_decl;
                                  }
#line 2937 "lang/y.tab.c"
    break;

  case 144: /* type_decl: TYPE IDENTIFIER  */
#line 440 "lang/parser.y"
                                 {
                                      Ast *type_decl = ast_let(AST_ID_LOC((yyvsp[0].vident), (yylsp[0])), NULL, NULL);
                                      type_decl->tag = AST_TYPE_DECL;
                                      SET_AST_LOC(type_decl, (yyloc));
                                      (yyval.ast_node_ptr) = type_decl;
                                   }
#line 2948 "lang/y.tab.c"
    break;

  case 145: /* type_decl: TYPE type_args '=' type_expr  */
#line 447 "lang/parser.y"
                                 {
                                    Ast *args = (yyvsp[-2].ast_node_ptr);
                                    AstList *name_param = args->data.AST_LAMBDA.params;
                                    Ast *name = name_param->ast;
                                    args->data.AST_LAMBDA.params = name_param->next;
                                    if (args->data.AST_LAMBDA.type_annotations != NULL) {
                                      args->data.AST_LAMBDA.type_annotations =
                                          args->data.AST_LAMBDA.type_annotations->next;
                                    }
                                    args->data.AST_LAMBDA.len--;
                                    args->data.AST_LAMBDA.body = (yyvsp[0].ast_node_ptr);
                                    Ast *type_decl = ast_let(name, args, NULL);
                                    type_decl->tag = AST_TYPE_DECL;
                                    SET_AST_LOC(type_decl, (yyloc));
                                    (yyval.ast_node_ptr) = type_decl;
                                  }
#line 2969 "lang/y.tab.c"
    break;

  case 146: /* type_decl: TYPE type_args  */
#line 463 "lang/parser.y"
                   {
                                    Ast *args = (yyvsp[0].ast_node_ptr);
                                    AstList *name_param = args->data.AST_LAMBDA.params;
                                    Ast *name = name_param->ast;
                                    args->data.AST_LAMBDA.params = name_param->next;
                                    if (args->data.AST_LAMBDA.type_annotations != NULL) {
                                      args->data.AST_LAMBDA.type_annotations =
                                          args->data.AST_LAMBDA.type_annotations->next;
                                    }
                                    args->data.AST_LAMBDA.len--;
                                    args->data.AST_LAMBDA.body = NULL;
                                    Ast *type_decl = ast_let(name, args, NULL);
                                    type_decl->tag = AST_TYPE_DECL;
                                    SET_AST_LOC(type_decl, (yyloc));
                                    (yyval.ast_node_ptr) = type_decl;
                                  }
#line 2990 "lang/y.tab.c"
    break;

  case 147: /* type_args: IDENTIFIER IDENTIFIER  */
#line 482 "lang/parser.y"
                                         { (yyval.ast_node_ptr) = ast_arg_list_push(ast_arg_list(AST_ID_LOC((yyvsp[-1].vident), (yylsp[-1])), NULL), AST_ID_LOC((yyvsp[0].vident), (yylsp[0])), NULL); }
#line 2996 "lang/y.tab.c"
    break;

  case 148: /* type_args: type_args IDENTIFIER  */
#line 483 "lang/parser.y"
                                         { (yyval.ast_node_ptr) = ast_arg_list_push((yyvsp[-1].ast_node_ptr), AST_ID_LOC((yyvsp[0].vident), (yylsp[0])), NULL); }
#line 3002 "lang/y.tab.c"
    break;

  case 149: /* fn_signature: type_expr ARROW type_expr  */
#line 486 "lang/parser.y"
                                        { (yyval.ast_node_ptr) = ast_fn_sig((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 3008 "lang/y.tab.c"
    break;

  case 150: /* fn_signature: fn_signature ARROW type_expr  */
#line 487 "lang/parser.y"
                                        { (yyval.ast_node_ptr) = ast_fn_sig_push((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 3014 "lang/y.tab.c"
    break;

  case 151: /* tuple_type: type_expr_no_tuple ',' type_expr_no_tuple  */
#line 491 "lang/parser.y"
                                              { (yyval.ast_node_ptr) = ast_tuple_type((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 3020 "lang/y.tab.c"
    break;

  case 152: /* tuple_type: tuple_type ',' type_expr_no_tuple  */
#line 492 "lang/parser.y"
                                             { (yyval.ast_node_ptr) = ast_tuple_type_push((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 3026 "lang/y.tab.c"
    break;

  case 153: /* type_expr: type_expr_no_tuple  */
#line 496 "lang/parser.y"
                              { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 3032 "lang/y.tab.c"
    break;

  case 154: /* type_expr: tuple_type  */
#line 497 "lang/parser.y"
                              { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 3038 "lang/y.tab.c"
    break;

  case 155: /* type_expr_no_tuple: type_atom  */
#line 501 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = (yyvsp[0].ast_node_ptr); }
#line 3044 "lang/y.tab.c"
    break;

  case 156: /* type_expr_no_tuple: '|' type_atom  */
#line 502 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_list((yyvsp[0].ast_node_ptr)); }
#line 3050 "lang/y.tab.c"
    break;

  case 157: /* type_expr_no_tuple: type_expr_no_tuple '|' type_atom  */
#line 503 "lang/parser.y"
                                     { (yyval.ast_node_ptr) = ast_list_push((yyvsp[-2].ast_node_ptr), (yyvsp[0].ast_node_ptr)); }
#line 3056 "lang/y.tab.c"
    break;

  case 158: /* type_expr_no_tuple: fn_signature  */
#line 504 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_fn_signature_of_list((yyvsp[0].ast_node_ptr)); }
#line 3062 "lang/y.tab.c"
    break;

  case 159: /* type_expr_no_tuple: type_atom TRIPLE_DOT  */
#line 505 "lang/parser.y"
                                    { (yyval.ast_node_ptr) = ast_variadic_expr((yyvsp[-1].ast_node_ptr)); }
#line 3068 "lang/y.tab.c"
    break;

  case 160: /* type_atom: IDENTIFIER  */
#line 509 "lang/parser.y"
                              { (yyval.ast_node_ptr) = AST_ID_LOC((yyvsp[0].vident), (yylsp[0])); }
#line 3074 "lang/y.tab.c"
    break;

  case 161: /* type_atom: IDENTIFIER '=' INTEGER  */
#line 510 "lang/parser.y"
                              { (yyval.ast_node_ptr) = ast_let(AST_ID_LOC((yyvsp[-2].vident), (yylsp[-2])), AST_CONST(AST_INT, (yyvsp[0].vint)), NULL); }
#line 3080 "lang/y.tab.c"
    break;

  case 162: /* type_atom: IDENTIFIER OF type_atom  */
#line 511 "lang/parser.y"
                              { (yyval.ast_node_ptr) = ast_cons_decl(TOKEN_OF, AST_ID_LOC((yyvsp[-2].vident), (yylsp[-2])), (yyvsp[0].ast_node_ptr)); }
#line 3086 "lang/y.tab.c"
    break;

  case 163: /* type_atom: IDENTIFIER ':' type_expr_no_tuple  */
#line 512 "lang/parser.y"
                                       { (yyval.ast_node_ptr) = ast_assoc(AST_ID_LOC((yyvsp[-2].vident), (yylsp[-2])), (yyvsp[0].ast_node_ptr)); }
#line 3092 "lang/y.tab.c"
    break;

  case 164: /* type_atom: '(' type_expr ')'  */
#line 513 "lang/parser.y"
                              { (yyval.ast_node_ptr) = (yyvsp[-1].ast_node_ptr); }
#line 3098 "lang/y.tab.c"
    break;

  case 165: /* type_atom: '(' type_expr_no_tuple ',' ')'  */
#line 514 "lang/parser.y"
                                   { (yyval.ast_node_ptr) = ast_tuple_type_single((yyvsp[-2].ast_node_ptr)); }
#line 3104 "lang/y.tab.c"
    break;

  case 166: /* type_atom: '(' tuple_type ',' ')'  */
#line 515 "lang/parser.y"
                              { (yyval.ast_node_ptr) = (yyvsp[-2].ast_node_ptr); }
#line 3110 "lang/y.tab.c"
    break;

  case 167: /* type_atom: TOK_VOID  */
#line 516 "lang/parser.y"
                              { (yyval.ast_node_ptr) = ast_void(); }
#line 3116 "lang/y.tab.c"
    break;

  case 168: /* type_atom: IDENTIFIER '.' IDENTIFIER  */
#line 517 "lang/parser.y"
                              {
                                Ast *record = ast_identifier((yyvsp[-2].vident));
                                Ast *member = ast_identifier((yyvsp[0].vident));
                                SET_AST_LOC(record, (yylsp[-2]));
                                SET_AST_LOC(member, (yylsp[0]));
                                (yyval.ast_node_ptr) = ast_record_access(record, member);
                                SET_AST_LOC((yyval.ast_node_ptr), (yyloc));
                              }
#line 3129 "lang/y.tab.c"
    break;


#line 3133 "lang/y.tab.c"

      default: break;
    }
  /* User semantic actions sometimes alter yychar, and that requires
     that yytoken be updated with the new translation.  We take the
     approach of translating immediately before every use of yytoken.
     One alternative is translating here after every semantic action,
     but that translation would be missed if the semantic action invokes
     YYABORT, YYACCEPT, or YYERROR immediately after altering yychar or
     if it invokes YYBACKUP.  In the case of YYABORT or YYACCEPT, an
     incorrect destructor might then be invoked immediately.  In the
     case of YYERROR or YYBACKUP, subsequent parser actions might lead
     to an incorrect destructor call or verbose syntax error message
     before the lookahead is translated.  */
  YY_SYMBOL_PRINT ("-> $$ =", YY_CAST (yysymbol_kind_t, yyr1[yyn]), &yyval, &yyloc);

  YYPOPSTACK (yylen);
  yylen = 0;

  *++yyvsp = yyval;
  *++yylsp = yyloc;

  /* Now 'shift' the result of the reduction.  Determine what state
     that goes to, based on the state we popped back to and the rule
     number reduced by.  */
  {
    const int yylhs = yyr1[yyn] - YYNTOKENS;
    const int yyi = yypgoto[yylhs] + *yyssp;
    yystate = (0 <= yyi && yyi <= YYLAST && yycheck[yyi] == *yyssp
               ? yytable[yyi]
               : yydefgoto[yylhs]);
  }

  goto yynewstate;


/*--------------------------------------.
| yyerrlab -- here on detecting error.  |
`--------------------------------------*/
yyerrlab:
  /* Make sure we have latest lookahead translation.  See comments at
     user semantic actions for why this is necessary.  */
  yytoken = yychar == YYEMPTY ? YYSYMBOL_YYEMPTY : YYTRANSLATE (yychar);
  /* If not already recovering from an error, report this error.  */
  if (!yyerrstatus)
    {
      ++yynerrs;
      yyerror (YY_("syntax error"));
    }

  yyerror_range[1] = yylloc;
  if (yyerrstatus == 3)
    {
      /* If just tried and failed to reuse lookahead token after an
         error, discard it.  */

      if (yychar <= YYEOF)
        {
          /* Return failure if at end of input.  */
          if (yychar == YYEOF)
            YYABORT;
        }
      else
        {
          yydestruct ("Error: discarding",
                      yytoken, &yylval, &yylloc);
          yychar = YYEMPTY;
        }
    }

  /* Else will try to reuse lookahead token after shifting the error
     token.  */
  goto yyerrlab1;


/*---------------------------------------------------.
| yyerrorlab -- error raised explicitly by YYERROR.  |
`---------------------------------------------------*/
yyerrorlab:
  /* Pacify compilers when the user code never invokes YYERROR and the
     label yyerrorlab therefore never appears in user code.  */
  if (0)
    YYERROR;
  ++yynerrs;

  /* Do not reclaim the symbols of the rule whose action triggered
     this YYERROR.  */
  YYPOPSTACK (yylen);
  yylen = 0;
  YY_STACK_PRINT (yyss, yyssp);
  yystate = *yyssp;
  goto yyerrlab1;


/*-------------------------------------------------------------.
| yyerrlab1 -- common code for both syntax error and YYERROR.  |
`-------------------------------------------------------------*/
yyerrlab1:
  yyerrstatus = 3;      /* Each real token shifted decrements this.  */

  /* Pop stack until we find a state that shifts the error token.  */
  for (;;)
    {
      yyn = yypact[yystate];
      if (!yypact_value_is_default (yyn))
        {
          yyn += YYSYMBOL_YYerror;
          if (0 <= yyn && yyn <= YYLAST && yycheck[yyn] == YYSYMBOL_YYerror)
            {
              yyn = yytable[yyn];
              if (0 < yyn)
                break;
            }
        }

      /* Pop the current state because it cannot handle the error token.  */
      if (yyssp == yyss)
        YYABORT;

      yyerror_range[1] = *yylsp;
      yydestruct ("Error: popping",
                  YY_ACCESSING_SYMBOL (yystate), yyvsp, yylsp);
      YYPOPSTACK (1);
      yystate = *yyssp;
      YY_STACK_PRINT (yyss, yyssp);
    }

  YY_IGNORE_MAYBE_UNINITIALIZED_BEGIN
  *++yyvsp = yylval;
  YY_IGNORE_MAYBE_UNINITIALIZED_END

  yyerror_range[2] = yylloc;
  ++yylsp;
  YYLLOC_DEFAULT (*yylsp, yyerror_range, 2);

  /* Shift the error token.  */
  YY_SYMBOL_PRINT ("Shifting", YY_ACCESSING_SYMBOL (yyn), yyvsp, yylsp);

  yystate = yyn;
  goto yynewstate;


/*-------------------------------------.
| yyacceptlab -- YYACCEPT comes here.  |
`-------------------------------------*/
yyacceptlab:
  yyresult = 0;
  goto yyreturnlab;


/*-----------------------------------.
| yyabortlab -- YYABORT comes here.  |
`-----------------------------------*/
yyabortlab:
  yyresult = 1;
  goto yyreturnlab;


/*-----------------------------------------------------------.
| yyexhaustedlab -- YYNOMEM (memory exhaustion) comes here.  |
`-----------------------------------------------------------*/
yyexhaustedlab:
  yyerror (YY_("memory exhausted"));
  yyresult = 2;
  goto yyreturnlab;


/*----------------------------------------------------------.
| yyreturnlab -- parsing is finished, clean up and return.  |
`----------------------------------------------------------*/
yyreturnlab:
  if (yychar != YYEMPTY)
    {
      /* Make sure we have latest lookahead translation.  See comments at
         user semantic actions for why this is necessary.  */
      yytoken = YYTRANSLATE (yychar);
      yydestruct ("Cleanup: discarding lookahead",
                  yytoken, &yylval, &yylloc);
    }
  /* Do not reclaim the symbols of the rule whose action triggered
     this YYABORT or YYACCEPT.  */
  YYPOPSTACK (yylen);
  YY_STACK_PRINT (yyss, yyssp);
  while (yyssp != yyss)
    {
      yydestruct ("Cleanup: popping",
                  YY_ACCESSING_SYMBOL (+*yyssp), yyvsp, yylsp);
      YYPOPSTACK (1);
    }
#ifndef yyoverflow
  if (yyss != yyssa)
    YYSTACK_FREE (yyss);
#endif

  return yyresult;
}

#line 526 "lang/parser.y"



void yyerror(const char *s) {
  parse_record_error(s, yylineno, yycolumn, yyabsoluteoffset, yytext,
                     pctx.cur_script);
  fprintf(stderr, "Error: %s at %d:%d near '%s' in %s\n", s, yylineno, yycolumn, yytext, pctx.cur_script);
}
#endif _LANG_TAB_H
