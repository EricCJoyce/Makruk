/*

sudo docker run --rm -v $(pwd):/src -u $(id -u):$(id -g) --mount type=bind,source=$(pwd),target=/home/src c-wasm em++ -I ./ -Os -s STANDALONE_WASM -s INITIAL_MEMORY=16777216 -s STACK_SIZE=1048576 -s EXPORTED_FUNCTIONS="['_getMaxPly','_getInputBuffer','_getParametersBuffer','_getQueryGameStateBuffer','_getQueryMoveBuffer','_getAnswerGameStateBuffer','_getAnswerMovesBuffer','_getOutputBuffer','_getZobristHashBuffer','_getTranspositionTableBuffer','_getNegamaxSearchBuffer','_getNegamaxMovesBuffer','_getKillerMovesBuffer','_getHistoryTableBuffer','_getRepetitionHistoryBuffer','_getRepetitionPathBuffer','_getAnswerRepetitionStateBuffer','_getStatisticsBuffer','_setSearchId','_getSearchId','_getStatus','_setControlFlag','_unsetControlFlag','_getControlByte','_setTargetDepth','_getTargetDepth','_getDepthAchieved','_resetNodesSearched','_getNodesSearched','_finalDepthAchieved','_finalScore','_getNodeStackSize','_getMovesArenaSize','_initSearch','_incTranspoTableGeneration','_ageHistoryTable','_getTTProbes','_getTTHits','_getTTCutoffs','_getTTDepthQualified','_negamax']" -Wl,--no-entry "negamax.cpp" -o "negamax.wasm"

*/

#include <algorithm>                                                /* For std::max() and std::min(). */
#include <limits>                                                   /* For std::numeric_limits. */
#include <cmath>                                                    /* For std::isfinite(), std::abs(). */

#include "transposition.h"                                          /* Include the Transposition Table library. */
#include "zobrist.h"                                                /* Include the Zobrist hasher, which is an array of unsigned long longs (64-bit ints). */

#define _GAMESTATE_BYTE_SIZE                    66                  /* Number of bytes needed to encode a game state. */
#define _MOVE_BYTE_SIZE                          2                  /* Number of bytes needed to encode a move. */
#define _MAX_MOVES                             256                  /* A (generous) upper bound on how many moves may be made by a team in a single turn. */
#define _NONE                                   64                  /* Required as a "blank" value without #include "gamestate.h". */
static_assert(MOVE_CTR_0 + 128 < ZHASH_TABLE_SIZE, "Zobrist table must include all 129 countdown keys.");

#define _WHITE_TO_MOVE                           0                  /* Copied from gamestate.h. */
#define _BLACK_TO_MOVE                           1                  /* Copied from gamestate.h. */

#define _MAX_PLY                                 6                  /* Deepest possible depth. */
#define _QUIESCENCE_MAX_PLY                      4                  /* Maximum tactical extension; one extra ply is allowed for a check evasion. */
#define _QUIESCENCE_HARD_LIMIT      (_QUIESCENCE_MAX_PLY + 1)

#define _PARAMETER_ARRAY_SIZE                   12                  /* Number of bytes needed to store search parameters. */

#define _NEGAMAX_NODE_STACK_CAPACITY            32                  /* Maximum simultaneously live DFS nodes. This size should be a power of 2
                                                                       that comfortably upper-bounds (_MAX_PLY + _QUIESCENCE_HARD_LIMIT + 1). */
#define _NEGAMAX_MOVE_ARENA_CAPACITY          4096                  /* Maximum move records owned by simultaneously live nodes.
                                                                       Should be a power of 2 that safely exceeds
                                                                         (_MAX_PLY + _QUIESCENCE_HARD_LIMIT + 1) * _MAX_MOVES. */
static_assert(_NEGAMAX_NODE_STACK_CAPACITY >= (_MAX_PLY + _QUIESCENCE_HARD_LIMIT + 1), "Negamax node stack is too small for configured search depth.");
static_assert(_NEGAMAX_MOVE_ARENA_CAPACITY >= (_MAX_PLY + _QUIESCENCE_HARD_LIMIT + 1) * _MAX_MOVES, "Negamax move arena is too small for worst-case live move lists.");

#define _NEGAMAX_NODE_BYTE_SIZE                118                  /* Number of bytes needed to store a negamax node. */
#define _NEGAMAX_MOVE_BYTE_SIZE                  3                  /* Number of bytes needed to store a negamax move. */

static_assert(_NEGAMAX_NODE_BYTE_SIZE == _GAMESTATE_BYTE_SIZE + 4 + 2 * _MOVE_BYTE_SIZE + 12 + 2 + 16 + 8 + _MOVE_BYTE_SIZE + 2 + 2,
              "Serialized node layout must remain compatible with JavaScript.");
static_assert(_NEGAMAX_MOVE_BYTE_SIZE == _MOVE_BYTE_SIZE + 1, "Incorrect serialized move width.");

#define _KILLER_MOVE_PER_PLY                     2                  /* Typical for other chess engines. */
#define _KILLER_MOVE_MAX_DEPTH                  64                  /* Simply something "comfortably large". */
#define KILLER_NOT_FOUND                         0
#define KILLER_FOUND_FIRST                       1
#define KILLER_FOUND_SECOND                      2

#define PARAM_BUFFER_SEARCHID_OFFSET          0x00                  /* Bytes into "inputParametersBuffer", where the search ID begins. */
#define PARAM_BUFFER_STATUS_OFFSET            0x04                  /* Bytes into "inputParametersBuffer", where the status byte exists. */
#define PARAM_BUFFER_COMMAND_OFFSET           0x05                  /* Bytes into "inputParametersBuffer", where the command byte exists. */
#define PARAM_BUFFER_TARGETDEPTH_OFFSET       0x06                  /* Bytes into "inputParametersBuffer", where the target depth byte exists. */
#define PARAM_BUFFER_DEPTHACHIEVED_OFFSET     0x07                  /* Bytes into "inputParametersBuffer", where the depth achieved byte exists. */
#define PARAM_BUFFER_NODESSEARCHED_OFFSET     0x08                  /* Bytes into "inputParametersBuffer", where the node count begins. */
                                                                    //  Meaning                                            Is root output trustworthy?
                                                                    //  =====================================================================================
#define STATUS_IDLE                           0x00                  /*  No search running. Awaiting instructions.          NO                               */
#define STATUS_RUNNING                        0x01                  /*  Search running. More pulses needed.                Not yet                          */
#define STATUS_DONE                           0x02                  /*  Search completed.                                  YES                              */
#define STATUS_STOP_REQUESTED                 0x03                  /*  Will halt the present search at                    Only previously completed result
                                                                        the next safe point. Clean voluntary stop.                                          */
#define STATUS_STOP_TIME                      0x04                  /*  Will halt the present search at
                                                                        the next safe point. Clean time-budget stop.       Only previously completed result */
#define STATUS_ABORTED                        0x05                  /*  Search was hard-killed.                            Don't trust partial work         */
#define STATUS_ERROR                          0xFF                  /*  An error has occurred.                             NO                               */

#define CTRL_STOP_REQUESTED                   0x01                  /* Set this byte in commandFlags to request that the present search stop. */
#define CTRL_HARD_ABORT                       0x02                  /* Set this byte in commandFlags to request that the present search abort. */
#define CTRL_STOP_TIME                        0x04                  /* Set this byte in commandFlags to indicate that search's time budget expired. */

#define _PHASE_ENTER_NODE                        0                  /* Go to enterNode_step()  when entering negamax(). */
#define _PHASE_GEN_AND_ORDER                     1                  /* Go to expansion_step()  when entering negamax(). */
#define _PHASE_NEXT_MOVE                         2                  /* Go to nextMove_step()   when entering negamax(). */
#define _PHASE_AFTER_CHILD                       3                  /* Go to afterChild_step() when entering negamax(). */
#define _PHASE_FINISH_NODE                       4                  /* Go to finishNode_step() when entering negamax(). */
#define _PHASE_COMPLETE                          5                  /* Write to output buffer when entering negamax() and signal search completion.  */

#define NN_FLAG_IN_CHECK                      0x20                  /* Indicates that the side to move is in check here (cached). */
#define NN_SET_FLAG(node, f)                 ((node)->flags |=  (f))
#define NN_CLEAR_FLAG(node, f)               ((node)->flags &= ~(f))
#define NN_HAS_FLAG(node, f)          (((node)->flags &   (f)) != 0)


#define MOVE_SORTING_KILLER_MOVE_1_BONUS       800                  /* Sizable bonus for being a (fresh) killer move. */
#define MOVE_SORTING_KILLER_MOVE_2_BONUS       700                  /* Slightly diminished bonus for being a (less fresh) killer move. */

#define MOVEFLAG_QUIET                           0                  /* The move is neither a capture, nor a promotion. */
#define MOVEFLAG_NOISY                           1                  /* The move is a capture, or a promotion (or both). */

#define _STATS_BUFFER_SIZE                      16                  /* Size of the buffer used to track statistics across pulses. */

#define STATS_TT_PROBES_OFFSET                   0                  /* Offset of the TT probe count. */
#define STATS_TT_HITS_OFFSET                     4                  /* Offset of the TT hit count. */
#define STATS_TT_DEPTH_QUALIFIED_OFFSET          8                  /* Offset of the TT qualified count. */
#define STATS_TT_CUTOFFS_OFFSET                 12                  /* Offset of the TT cutoffs count. */

#define _REPETITION_HISTORY_CAPACITY           128                  /* Existing real-position history capacity. */
#define _REPETITION_PATH_CAPACITY      _NEGAMAX_NODE_STACK_CAPACITY /*  */
#define _REPETITION_PATH_PREFIX_CAPACITY         1                  /*  */
#define _REPETITION_PATH_HEADER_SIZE             1                  /*  */
#define _REPETITION_STATE_BYTE_SIZE             65                  /* (A simplified form of the game state encoding.) */
#define HISTORY_DRAW                             1                  /* Game-logic verdict: the occurrence count causes a repetition draw. */

#define SEARCH_HASH_SALT        0xa0761d6478bd642fULL               /* Distinguish ordinary searches qualified by repetition history. */
#define QUIESCENCE_HASH_SALT    0x84f531ebf09c71d3ULL               /* Distinguish quiescence searches (also history-dependent). */

/**************************************************************************************************
 Typedefs  */

typedef struct NegamaxNodeType                                      //  TOTAL: 118 = _NEGAMAX_NODE_BYTE_SIZE bytes.
  {
    unsigned char gs[_GAMESTATE_BYTE_SIZE];                         //  (66 bytes) The given gamestate as a byte array.
    unsigned int parent;                                            //  (4 bytes) Index into "negamaxSearchBuffer" of this node's parent.
    unsigned char parentMove[_MOVE_BYTE_SIZE];                      //  (2 bytes) Describe the move that led from "parent" to this node.
    unsigned char bestMove[_MOVE_BYTE_SIZE];                        //  (2 bytes) Best move found so far from this node.

    unsigned int moveOffset;                                        //  (4 bytes) Index (inclusive) into a global move buffer where a chunk of child-moves STARTS.
    unsigned int moveCount;                                         //  (4 bytes) How many moves generated for this node.
    unsigned int moveNextPtr;                                       //  (4 bytes) The index of the MOVE TO TRY NEXT.

    signed char depth;                                              //  (1 byte) Counts down to 0, or to -1 if quiescence searching.
    unsigned char ply;                                              //  (1 byte) Distance from root (starts at 0).

    float originalAlpha;                                            //  (4 bytes) The alpha value saved at the top of the negamax call.
    float alpha;                                                    //  (4 bytes) Lower bound.
    float beta;                                                     //  (4 bytes) Upper bound.
    float value;                                                    //  (4 bytes) Value computed over this node's children and/or eventually returned.

    unsigned long long zhash;                                       //  (8 bytes) History-qualified TT key.
    unsigned char ttHint[_MOVE_BYTE_SIZE];                          //  (2 bytes) TT move for ordering only.
                                                                    //  (2 reserved bytes, formerly the rest of hIndex.)

    unsigned char phase;                                            //  (1 byte) In {_PHASE_ENTER_NODE, _PHASE_GEN_AND_ORDER, _PHASE_NEXT_MOVE,
                                                                    //               _PHASE_AFTER_CHILD, _PHASE_FINISH_NODE}.
    unsigned char flags;                                            //  (1 byte) Cached check flag.
  } NegamaxNode;

typedef struct NegamaxMoveType                                      //  TOTAL: 3 = _NEGAMAX_MOVE_BYTE_SIZE bytes.
  {
    unsigned char moveByteArray[_MOVE_BYTE_SIZE];                   //  (2 bytes) Enough bytes to encode a move.
    unsigned char quietMove;                                        //  (1 byte)  (Should be a bool.) "Quiet" moves are neither captures nor promotions.
  } NegamaxMove;

/**************************************************************************************************
 Prototypes  */

 /*  Imported from the Player object's evaluationEngine module.
     This gives you linguistic independence: leave tree-search to C++. */
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Prepare to query the Evaluation Engine by copying the Negamax Engine's
                                                                    //  query-gamestate-buffer contents into the Evaluation Engine's input-gamestate buffer.
__attribute__((import_module("env"), import_name("_copyQuery2EvalGSInput"))) void copyQuery2EvalGSInput();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Prepare to query the Evaluation Engine by copying the Negamax Engine's
                                                                    //  query-move-buffer contents into the Evaluation Engine's input-move buffer.
__attribute__((import_module("env"), import_name("_copyQuery2EvalMoveInput"))) void copyQuery2EvalMoveInput();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Copy the Evaluation Engine's output-gamestate
                                                                    //  to the Negamax Engine's answer-gamestate buffer.
__attribute__((import_module("env"), import_name("_copyEvalOutput2AnswerGSBuffer"))) void copyEvalOutput2AnswerGSBuffer();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Copy the Evaluation Engine's output-moves
                                                                    //  to the Negamax Engine's answer-moves buffer.
                                                                    //  (That is, copy the given number n of byte-chunks to the answer-moves buffer.)
__attribute__((import_module("env"), import_name("_copyEvalOutput2AnswerMovesBuffer"))) void copyEvalOutput2AnswerMovesBuffer(unsigned int);
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Copy the Evaluation Engine's repetition-detection encoding output-buffer
                                                                    //  to the Negamax Engine's repetition-detection answer-buffer.
__attribute__((import_module("env"), import_name("_copyEvalRepetitionOutput2AnswerRepetitionBuffer"))) void copyEvalRepetitionOutput2AnswerRepetitionBuffer();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Query the Evaluation Engine.
                                                                    //  Which side is to move in the GameState encoded in Evaluation Engine's input buffer?
__attribute__((import_module("env"), import_name("_sideToMove"))) unsigned char sideToMove();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Query the Evaluation Engine.
                                                                    //  Is the GameState encoded in Evaluation Engine's input buffer terminal?
__attribute__((import_module("env"), import_name("_isTerminal"))) bool isTerminal();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Query the Evaluation Engine.
                                                                    //  Is the side to move in the GameState encoded in Evaluation Engine's input buffer in check?
__attribute__((import_module("env"), import_name("_isSideToMoveInCheck"))) bool isSideToMoveInCheck();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Query the Evaluation Engine.
                                                                    //  Make Evaluation Engine write the child-state bytes resulting from the given move
                                                                    //  to the Evaluation Engine's output buffer.
__attribute__((import_module("env"), import_name("_makeMove"))) void makeMove();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Query the Evaluation Engine.
                                                                    //  Evaluate the GameState encoded in Evaluation Engine's input buffer?
__attribute__((import_module("env"), import_name("_evaluate"))) float evaluate();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Query the Evaluation Engine.
                                                                    //  Make Evaluation Engine write a sorted list of (child-state, move) tuples
                                                                    //  to the Evaluation Engine's output buffer.
__attribute__((import_module("env"), import_name("_getMoves"))) unsigned int getMoves();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Query the Evaluation Engine.
                                                                    //  Have Evaluation Engine encode the game state encoded in its input buffer
                                                                    //  as a FIDE-compliant array in its repetition-detection output buffer.
__attribute__((import_module("env"), import_name("_repetitionState"))) void repetitionState();
                                                                    //  Bridge between WebAssembly Modules:
                                                                    //  Query the Evaluation Engine.
                                                                    //  Is the given occurrence count sufficient to force a draw?
__attribute__((import_module("env"), import_name("_historyVerdict"))) unsigned char historyVerdict(unsigned char);

extern "C"
  {
    unsigned char getMaxPly(void);

    unsigned char* getInputBuffer(void);
    unsigned char* getParametersBuffer(void);
    unsigned char* getOutputBuffer(void);
    unsigned char* getQueryGameStateBuffer(void);
    unsigned char* getQueryMoveBuffer(void);
    unsigned char* getAnswerGameStateBuffer(void);
    unsigned char* getAnswerMovesBuffer(void);
    unsigned char* getZobristHashBuffer(void);
    unsigned char* getTranspositionTableBuffer(void);
    unsigned char* getNegamaxSearchBuffer(void);
    unsigned char* getNegamaxMovesBuffer(void);
    unsigned char* getKillerMovesBuffer(void);
    unsigned char* getHistoryTableBuffer(void);
    unsigned char* getRepetitionHistoryBuffer(void);
    unsigned char* getRepetitionPathBuffer(void);
    unsigned char* getAnswerRepetitionStateBuffer(void);
    unsigned char* getStatisticsBuffer(void);

    void setSearchId(unsigned int);
    unsigned int getSearchId(void);
    unsigned char getStatus(void);
    void setControlFlag(unsigned char);
    void unsetControlFlag(unsigned char);
    unsigned char getControlByte(void);
    void setTargetDepth(unsigned char);
    unsigned char getTargetDepth(void);
    unsigned char getDepthAchieved(void);
    void resetNodesSearched(void);
    unsigned int getNodesSearched(void);
    unsigned char finalDepthAchieved(void);
    float finalScore(void);
    unsigned int getNodeStackSize(void);
    unsigned int getMovesArenaSize(void);

    void initSearch(void);
    void incTranspoTableGeneration(void);
    void ageHistoryTable(void);
    unsigned int getTTProbes(void);
    unsigned int getTTHits(void);
    unsigned int getTTCutoffs(void);
    unsigned int getTTDepthQualified(void);
    bool negamax(void);
  }

void enterNode_step(unsigned int, NegamaxNode*);
void transpoProbe(unsigned int, NegamaxNode*);
void expansion_step(unsigned int, NegamaxNode*);
void nextMove_step(unsigned int, NegamaxNode*);
void afterChild_step(unsigned int, NegamaxNode*);
void finishNode_step(unsigned int, NegamaxNode*);

void quicksort(bool, signed int*, NegamaxMove*, unsigned int, unsigned int);
unsigned int partition(bool, signed int*, NegamaxMove*, unsigned int, unsigned int);

unsigned int restoreNegamaxSearchBufferLength(void);
unsigned int restoreNegamaxMoveBufferLength(void);
void saveNegamaxSearchBufferLength(unsigned int);
void saveNegamaxMoveBufferLength(unsigned int);
void restoreNode(unsigned int, NegamaxNode* );
void saveNode(NegamaxNode*, unsigned int);
void restoreMove(unsigned int, NegamaxMove*);
void saveMove(NegamaxMove*, unsigned int);

unsigned long long hash(unsigned char*);

unsigned char killerLookup(unsigned char, unsigned char*);
void killerAdd(unsigned char, unsigned char*);

unsigned int historyLookup(unsigned char, unsigned char*);
void historyUpdate(unsigned char, unsigned char, unsigned char*);

void incrementNodeCtr(void);
unsigned int statsGet(unsigned int);
void statsSet(unsigned int, unsigned int);
void statsIncrement(unsigned int);
void resetTTStats(void);

unsigned char repetitionPathPrefixLength(void);
unsigned int repetitionPathNodeOffset(unsigned int);
void saveRepetitionState(unsigned int);
unsigned int repetitionOccurrenceCount(unsigned int);
unsigned int repetitionHistoryLength(void);
static unsigned long long mixHistoryKey(unsigned long long);
static unsigned long long repetitionKey(const unsigned char*);
static bool prepareHistoryContext(void);

/**************************************************************************************************
 Globals  */
                                                                    //  66 bytes.
                                                                    //  Global array containing the serialized game state:
unsigned char inputGameStateBuffer[_GAMESTATE_BYTE_SIZE];           //  Input from Player.js to its negamaxEngine.

                                                                    //  12 bytes.
                                                                    //  Search ID:      4 bytes.
                                                                    //  Status:         1 byte.
                                                                    //  Control Flags:  1 byte.
                                                                    //  Target Depth:   1 byte.
                                                                    //  Depth Reached:  1 byte.
unsigned char inputParametersBuffer[_PARAMETER_ARRAY_SIZE];         //  Nodes Searched: 4 bytes.

                                                                    //  73 bytes.
                                                                    //  Global array containing: {serialized game state (sanity check),
                                                                    //                            1-byte uchar          (depth achieved),
                                                                    //                            serialized move       (move to make in this state),
                                                                    //                            4-byte float          (score)                      }
                                                                    //  Output from negamaxEngine to Player.js.
unsigned char outputBuffer[_GAMESTATE_BYTE_SIZE + 1 + _MOVE_BYTE_SIZE + 4];

                                                                    //  66 bytes.
                                                                    //  Global array containing the serialized (query) game state:
unsigned char queryGameStateBuffer[_GAMESTATE_BYTE_SIZE];           //  Input from negamaxEngine to evaluationEngine.

                                                                    //  2 bytes.
                                                                    //  Global array containing the serialized (query) move:
unsigned char queryMoveBuffer[_MOVE_BYTE_SIZE];                     //  Input from negamaxEngine to evaluationEngine.

                                                                    //  66 bytes.
                                                                    //  Global array containing a serialized (answer) game state:
unsigned char answerGameStateBuffer[_GAMESTATE_BYTE_SIZE];          //  Output from evaluationEngine to negamaxEngine.

                                                                    //  1,792 bytes.
                                                                    //  Global array containing: {serialized (answer-move, rough score, quiet-flag)}:
                                                                    //  Output from evaluationEngine to negamaxEngine.
unsigned char answerMovesBuffer[_MAX_MOVES * (_MOVE_BYTE_SIZE + 5)];//  The actual number of moves is returned by getMoves().

                                                                    //  ZHASH_TABLE_SIZE * 8 bytes (includes move-counter keys).
unsigned char zobristHashBuffer[ZHASH_TABLE_SIZE * 8];              //  Global array containing the serialized Zobrist-hasher values (unsigned long longs).
                                                                    //  "Keys" are simply unsinged int values #defined above.

                                                                    //  8,912,897 bytes.
                                                                    //  For "transpositionTableBuffer" included in "transposition.h".

                                                                    //  3,780 bytes.
                                                                    //  Flat, global array that behaves like a DFS stack for negamax nodes.
                                                                    //  First four bytes are for an unsigned int: the length of the array.
unsigned char negamaxSearchBuffer[4 + _NEGAMAX_NODE_STACK_CAPACITY * _NEGAMAX_NODE_BYTE_SIZE];

                                                                    //  12,292 bytes.
                                                                    //  Flat, global array that accumulates all moves for all nodes.
                                                                    //  First four bytes are for an unsigned int: the length of the array.
unsigned char negamaxMovesBuffer[4 + _NEGAMAX_MOVE_ARENA_CAPACITY * _NEGAMAX_MOVE_BYTE_SIZE];

                                                                    //  256 bytes.
                                                                    //  Each entry is [from_1, to_1, from_2, to_2].
                                                                    //  Number per ply, times 2 bytes per move, times max depth.
                                                                    //  (By definition, killer moves are "quiet"--neither captures nor promotions.
                                                                    //   therefore, no need to store promotion fields we won't use.)
                                                                    //  This buffer is arranged as:
                                                                    //  [ (ply-0 from, ply-0 to)         (ply-0 from, ply-0 to),
                                                                    //    (ply-1 from, ply-1 to)         (ply-1 from, ply-1 to),
                                                                    //    (ply-2 from, ply-2 to)         (ply-2 from, ply-2 to),
                                                                    //                               . . .
                                                                    //    (ply-MAX-1 from, ply-MAX-1 to) (ply-MAX-1 from, ply-MAX-1 to)  ]
unsigned char killerMovesTableBuffer[_KILLER_MOVE_PER_PLY * 2 * _KILLER_MOVE_MAX_DEPTH];

                                                                    //  8,192 bytes.
                                                                    //  2 is for 2 teams, white and black.
                                                                    //  Automatic promotions are identified as noisy by the evaluator.
                                                                    //  This buffer is arranged as:
                                                                    //  [ White to move, From-index 0,  To-indices 0 .. 63,
                                                                    //                   From-index 1,  To-indices 0 .. 63,
                                                                    //                   From-index 2,  To-indices 0 .. 63,
                                                                    //                                 . . .
                                                                    //                   From-index 63, To-indices 0 .. 63,
                                                                    //    Black to move, From-index 0,  To-indices 0 .. 63,
                                                                    //                   From-index 1,  To-indices 0 .. 63,
                                                                    //                   From-index 2,  To-indices 0 .. 63,
                                                                    //                                 . . .
unsigned char historyTableBuffer[2 * _NONE * _NONE];                //                   From-index 63, To-indices 0 .. 63  ]

                                                                    //  8,324 bytes.
                                                                    //  Actual positions preceding the current search root.
                                                                    //  First four bytes store the number of entries.
unsigned char repetitionHistoryBuffer[4 + _REPETITION_HISTORY_CAPACITY * _REPETITION_STATE_BYTE_SIZE];

                                                                    //  2,146 bytes.
                                                                    //    byte [0]: how many prefix states are active
                                                                    //  Current hypothetical DFS ancestry.
                                                                    //  Slot i corresponds directly to Negamax node-stack slot i.
unsigned char repetitionPathBuffer[_REPETITION_PATH_HEADER_SIZE + (_REPETITION_PATH_PREFIX_CAPACITY + _NEGAMAX_NODE_STACK_CAPACITY) * _REPETITION_STATE_BYTE_SIZE];

                                                                    //  65 bytes.
                                                                    //  Scratch answer returned by the game-specific module when Negamax asks
                                                                    //  for a canonical repetition state.
unsigned char answerRepetitionStateBuffer[_REPETITION_STATE_BYTE_SIZE];

                                                                    //  16 bytes.
                                                                    //  TT probe count:      4 bytes
                                                                    //  TT hits count:       4 bytes
                                                                    //  TT qualified count:  4 bytes
static unsigned long long rootHistoryContext;
static unsigned long long historyContextStack[_NEGAMAX_NODE_STACK_CAPACITY];

unsigned char statsBuffer[_STATS_BUFFER_SIZE];                      //  TT cutoffs count:    4 bytes

                                                                    //  ===================================================================
                                                                    //  The buffer sizes above fit within the 16 MiB allocation,
                                                                    //  including the 1 MiB native stack and the small history-key stack.

                                                                    //  Compile:   16,777,216 = 256 pages (cover units of 65,536).

/* Cervantes returns finite side-to-move values in [-1, +1], even at terminal nodes. */
static bool validScore(float score)
  {
    return std::isfinite(score) && std::abs(score) <= 1.0f;
  }

/**************************************************************************************************
 Maximum ply.  */

unsigned char getMaxPly(void)
  {
    return _MAX_PLY;
  }

/**************************************************************************************************
 Pointer-retrieval functions  */

/* Expose the global array declared here to JavaScript.
   Player.js writes bytes arrays here and then calls its "negamaxEngine". */
unsigned char* getInputBuffer(void)
  {
    return &inputGameStateBuffer[0];
  }

/* Expose the global array declared here to JavaScript.
   Player.js reads and writes byte arrays here. */
unsigned char* getParametersBuffer(void)
  {
    return &inputParametersBuffer[0];
  }

/* Expose the global array declared here to JavaScript.
   "negamaxEngine" writes its output here for Player.js to pick up: {gamestate as byte array, unsigned int as byte array, move as byte array}.
   This stands for {child state, depth searched, move to play in reply}. */
unsigned char* getOutputBuffer(void)
  {
    return &outputBuffer[0];
  }

/* Expose the global array declared here to JavaScript (just so we can address it).
   Player's "negamaxEngine" writes a game states as a byte array here and then calls Player.js's "evaluationEngine". */
unsigned char* getQueryGameStateBuffer(void)
  {
    return &queryGameStateBuffer[0];
  }

/* Expose the global array declared here to JavaScript (just so we can address it).
   Player's "negamaxEngine" writes a move as a byte array here and then calls Player.js's "evaluationEngine". */
unsigned char* getQueryMoveBuffer(void)
  {
    return &queryMoveBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getAnswerGameStateBuffer(void)
  {
    return &answerGameStateBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getAnswerMovesBuffer(void)
  {
    return &answerMovesBuffer[0];
  }

/* Expose the global array declared here to JavaScript (just so we can fill it).
   Filled once and read-only throughout a match. */
unsigned char* getZobristHashBuffer(void)
  {
    return &zobristHashBuffer[0];                                   //  Defined in zobrist.h.
  }

/* Expose the global array declared in "transposition.h" to JavaScript (just so we can address it). */
unsigned char* getTranspositionTableBuffer(void)
  {
    return &transpositionTableBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getNegamaxSearchBuffer(void)
  {
    return &negamaxSearchBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getNegamaxMovesBuffer(void)
  {
    return &negamaxMovesBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getKillerMovesBuffer(void)
  {
    return &killerMovesTableBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getHistoryTableBuffer(void)
  {
    return &historyTableBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getRepetitionHistoryBuffer(void)
  {
    return &repetitionHistoryBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getRepetitionPathBuffer(void)
  {
    return &repetitionPathBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getAnswerRepetitionStateBuffer(void)
  {
    return &answerRepetitionStateBuffer[0];
  }

/* Expose the global array decalred here to JavaScript (just so we can address it). */
unsigned char* getStatisticsBuffer(void)
  {
    return &statsBuffer[0];
  }

/**************************************************************************************************
 Search parameter functions  */

/* Set the search ID. */
void setSearchId(unsigned int searchId)
  {
    unsigned char buffer4[4];
    unsigned char i;

    memcpy(buffer4, (unsigned char*)(&searchId), 4);                //  Force the unsigned int into a 4-byte temp buffer.
    for(i = 0; i < 4; i++)                                          //  Copy bytes to parameters buffer.
      inputParametersBuffer[PARAM_BUFFER_SEARCHID_OFFSET + i] = buffer4[i];

    return;
  }

/* Retrieve the search ID from the parameters buffer. */
unsigned int getSearchId(void)
  {
    unsigned int searchId;
    unsigned char buffer4[4];
    unsigned char i;

    for(i = 0; i < 4; i++)
      buffer4[i] = inputParametersBuffer[PARAM_BUFFER_SEARCHID_OFFSET + i];

    memcpy(&searchId, buffer4, 4);                                  //  Force the 4-byte buffer into an unsigned int.

    return searchId;
  }

/* Retrieve the search status from the parameters buffer. */
unsigned char getStatus(void)
  {
    return inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET];
  }

/* Set a bit (or bits) in the command byte. */
void setControlFlag(unsigned char flag)
  {
    inputParametersBuffer[PARAM_BUFFER_COMMAND_OFFSET] |= flag;
    return;
  }

/* Unset a bit (or bits) in the command byte. */
void unsetControlFlag(unsigned char flag)
  {
    inputParametersBuffer[PARAM_BUFFER_COMMAND_OFFSET] &= ~(flag);
    return;
  }

/* Retrieve the command byte. */
unsigned char getControlByte(void)
  {
    return inputParametersBuffer[PARAM_BUFFER_COMMAND_OFFSET];
  }

/* Set the target depth. */
void setTargetDepth(unsigned char depth)
  {
    inputParametersBuffer[PARAM_BUFFER_TARGETDEPTH_OFFSET] = depth;
    return;
  }

/* Retrieve the target depth. */
unsigned char getTargetDepth(void)
  {
    return inputParametersBuffer[PARAM_BUFFER_TARGETDEPTH_OFFSET];
  }

/* Retrieve the depth achieved by search (so far). */
unsigned char getDepthAchieved(void)
  {
    return inputParametersBuffer[PARAM_BUFFER_DEPTHACHIEVED_OFFSET];
  }

/* Reset the number of nodes searched to zero. */
void resetNodesSearched(void)
  {
    unsigned int ctr;
    unsigned char buffer4[4];
    unsigned char i;

    ctr = 0;

    memcpy(buffer4, (unsigned char*)(&ctr), 4);                     //  Force the unsigned int into a 4-byte temp buffer.
    for(i = 0; i < 4; i++)                                          //  Copy bytes to parameters buffer.
      inputParametersBuffer[PARAM_BUFFER_NODESSEARCHED_OFFSET + i] = buffer4[i];

    return;
  }

/* Retrieve the number of nodes searched. */
unsigned int getNodesSearched(void)
  {
    unsigned int ctr;
    unsigned char buffer4[4];
    unsigned char i;

    for(i = 0; i < 4; i++)
      buffer4[i] = inputParametersBuffer[PARAM_BUFFER_NODESSEARCHED_OFFSET + i];

    memcpy(&ctr, buffer4, 4);                                       //  Force the 4-byte buffer into an unsigned int.

    return ctr;
  }

/* Read the depth achieved from "outputBuffer" and return it as a value. */
unsigned char finalDepthAchieved(void)
  {
    return outputBuffer[_GAMESTATE_BYTE_SIZE];
  }

/* Read the score from "outputBuffer" and return it as a value. */
float finalScore(void)
  {
    float score;
    unsigned char buffer4[4];
    unsigned char i;

    for(i = 0; i < 4; i++)
      buffer4[i] = outputBuffer[_GAMESTATE_BYTE_SIZE + 1 + _MOVE_BYTE_SIZE + i];

    memcpy(&score, buffer4, 4);                                     //  Force the 4-byte buffer into a float.

    return score;
  }

/* (Diagnostic) */
unsigned int getNodeStackSize(void)
  {
    return restoreNegamaxSearchBufferLength();
  }

/* (Diagnostic) */
unsigned int getMovesArenaSize(void)
  {
    return restoreNegamaxMoveBufferLength();
  }

/**************************************************************************************************
 Negamax-search functions  */

/* Initialize the root node for (interruptable) negamax search. */
void initSearch(void)
  {
    NegamaxNode root;
    unsigned char depth;
    unsigned int i;
                                                                    //  Set status to RUNNING.
    inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_RUNNING;

    inputParametersBuffer[PARAM_BUFFER_DEPTHACHIEVED_OFFSET] = 0;
    resetTTStats();                                                 //  Reset transposition-table statistics.
    if(getGeneration() == 0)
      incGeneration();

    if(!prepareHistoryContext())
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return;
      }

    for(i = 0; i < _GAMESTATE_BYTE_SIZE; i++)                       //  Copy root gamestate byte array from global "inputGameStateBuffer"
      root.gs[i] = inputGameStateBuffer[i];                         //  to negamax root node.

    root.parent = 0;                                                //  Set root's parent index to...

    root.parentMove[0] = _NONE;                                     //  Set the root's parent-move to a blank-move.
    root.parentMove[1] = _NONE;

    root.bestMove[0] = _NONE;                                       //  Set the root's best-move to a blank-move.
    root.bestMove[1] = _NONE;

    root.moveOffset = 0;                                            //  Set offset into moves buffer for the children of root.
    root.moveCount = 0;                                             //  Set the number of children root has.
    root.moveNextPtr = 0;                                           //  Set the index to which root's children iterator currently points.

    depth = inputParametersBuffer[PARAM_BUFFER_TARGETDEPTH_OFFSET]; //  Retrieve target-depth parameter, clamp minimum to 1, clamp maximum to _MAX_PLY.
    if(depth < 1)
      depth = 1;
    else if(depth > _MAX_PLY)
      depth = _MAX_PLY;
    inputParametersBuffer[PARAM_BUFFER_TARGETDEPTH_OFFSET] = depth;

    root.depth = (signed char)depth;                                //  Set root's depth to "depth".
    root.ply = 0;                                                   //  Set root's ply to zero.

    root.originalAlpha = -std::numeric_limits<float>::infinity();   //  Initialize root's originalAlpha.
    root.alpha = -std::numeric_limits<float>::infinity();           //  Initialize root's alpha.
    root.beta = std::numeric_limits<float>::infinity();             //  Initialize root's beta.
    root.value = -std::numeric_limits<float>::infinity();           //  Initialize root's value.

    root.zhash = 0L;                                                //  Initialize root's zhash.
    root.ttHint[0] = _NONE;
    root.ttHint[1] = _NONE;

    root.phase = _PHASE_ENTER_NODE;                                 //  Indicate that no work has been done on this node yet:
                                                                    //  the first thing to try is a transposition table lookup.
    root.flags = 0;                                                 //  No cached flags yet.

    saveNegamaxSearchBufferLength(1);                               //  Write number of NegamaxNodes in "negamaxSearchBuffer".
    saveNegamaxMoveBufferLength(0);                                 //  Blank out the move buffer.
    saveNode(&root, 0);                                             //  Write serialized node to head of "negamaxSearchBuffer".

    return;
  }

/* HEARTBEAT NEGAMAX

   Depth-first search for a two-player, perfect-information, zero-sum game.
   Uses alpha-beta pruning and a transposition table.

   So that tree search does not overwhelm the client-side CPU, negamax must be redesigned in a "heartbeat" manner. */
bool negamax(void)
  {
    unsigned char status;
    unsigned int stackLength;

    unsigned int gsIndex;
    NegamaxNode node;
                                                                    //  Retrieve control flags.
    unsigned char controlFlags = inputParametersBuffer[PARAM_BUFFER_COMMAND_OFFSET];

    unsigned char buffer4[4];
    unsigned int i, j;

    if(getStatus() != STATUS_RUNNING)                               //  Completed/stopped searches are immutable until initSearch().
      return true;

    //////////////////////////////////////////////////////////////////  Is search halting?
    if(controlFlags & CTRL_HARD_ABORT)                              //  Bail out immediately.
      {
                                                                    //  Set status to aborted.
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ABORTED;
        return true;
      }

    //////////////////////////////////////////////////////////////////  Is search halting because of the time budget?
    if(controlFlags & CTRL_STOP_TIME)
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_STOP_TIME;
        return true;
      }

    //////////////////////////////////////////////////////////////////  Search was stopped deliberately at a heartbeat boundary.
    if(controlFlags & CTRL_STOP_REQUESTED)                          //  Internal buffers are structurally sound, but this particular search
      {                                                             //  did not necessarily produce a completed root result.
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_STOP_REQUESTED;
        return true;
      }

    //////////////////////////////////////////////////////////////////  Proceed.
    stackLength = restoreNegamaxSearchBufferLength();
                                                                    //  Guard both serialized stacks.
    if(stackLength == 0 || stackLength > _NEGAMAX_NODE_STACK_CAPACITY || restoreNegamaxMoveBufferLength() > _NEGAMAX_MOVE_ARENA_CAPACITY)
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return true;
      }

    gsIndex = stackLength - 1;                                      //  Index for top of stack is length minus one.
    restoreNode(gsIndex, &node);                                    //  Restore the node at the top of the stack.

    switch(node.phase)
      {
        //////////////////////////////////////////////////////////////  First operations with a node.
        case _PHASE_ENTER_NODE:                                     //  - Compute the hash for this node.
                                                                    //  - Test whether the given game state is terminal.
                                                                    //  - Probe the transposition table for a cutoff or ordering hint.
          enterNode_step(gsIndex, &node);
          break;

        //////////////////////////////////////////////////////////////  Generate moves/children.
        case _PHASE_GEN_AND_ORDER:                                  //  - Get moves for the given game state (scored fast-n-cheap by Evaluation Module).
                                                                    //  - Update those scores using information from the Negamax Module.
                                                                    //  - Sort moves by these scores.
                                                                    //  - Append sorted (best-first) moves to "negamaxMoveBuffer".
          expansion_step(gsIndex, &node);
          break;

        //////////////////////////////////////////////////////////////  Whichever child-move is next to try for the top node,
                                                                    //  apply it to the game state and make a new node out of it.
        case _PHASE_NEXT_MOVE:                                      //  - Check whether all moves of the given node have been searched already.
                                                                    //  - If not, apply the next move to the node's game state, get a new game state.
                                                                    //  - Make a new node out of this new game state and push it to the node stack.
          nextMove_step(gsIndex, &node);
          break;

        //////////////////////////////////////////////////////////////  Incorporate the node's data into its parent.
        case _PHASE_AFTER_CHILD:                                    //  - Update the node's parent's value.
                                                                    //  - Test for cutoffs.
                                                                    //  - Update killers and history heuristic.
          afterChild_step(gsIndex, &node);
          break;

        //////////////////////////////////////////////////////////////  Write to the Transpo Table.
        case _PHASE_FINISH_NODE:
          finishNode_step(gsIndex, &node);
          break;

        //////////////////////////////////////////////////////////////  Write to outputBuffer and signal search completion.
        case _PHASE_COMPLETE:
          if(gsIndex != 0 || !validScore(node.value))
            {
              inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
              break;
            }
          i = 0;
          for(j = 0; j < _GAMESTATE_BYTE_SIZE; j++)                 //  Copy game state to output buffer.
            outputBuffer[i++] = node.gs[j];
                                                                    //  When the root completes, the depth achieved equals the depth requested.
          inputParametersBuffer[PARAM_BUFFER_DEPTHACHIEVED_OFFSET] = (unsigned char)node.depth;
                                                                    //  Copy depth to output buffer.
          outputBuffer[i++] = inputParametersBuffer[PARAM_BUFFER_DEPTHACHIEVED_OFFSET];

          for(j = 0; j < _MOVE_BYTE_SIZE; j++)                      //  Copy best move for this state, as determined by depth, to output buffer.
            outputBuffer[i++] = node.bestMove[j];

          memcpy(buffer4, (unsigned char*)(&node.value), 4);        //  Force the float into a 4-byte temp buffer.
          for(j = 0; j < 4; j++)                                    //  Copy bytes to output buffer.
            outputBuffer[i++] = buffer4[j];

                                                                    //  Indicate that search is DONE.
          inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_DONE;

          break;

        //////////////////////////////////////////////////////////////  Unknown phases are errors.
        default:
          inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;

          break;
      }

    status = inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET];
                                                                    //  True: search is complete (or crashed or halted); False: search is ongoing.
    return (status == STATUS_DONE           ||
            status == STATUS_STOP_REQUESTED ||
            status == STATUS_STOP_TIME      ||
            status == STATUS_ABORTED        ||
            status == STATUS_ERROR          );
  }

/* Both square indices must be in range and distinct; the legal generator verifies the pair at the root. */
static bool validMoveEncoding(const unsigned char* move)
  {
    return (move[0] < _NONE && move[1] < _NONE && move[0] != move[1]);
  }

/* HEARTBEAT NEGAMAX: _PHASE_ENTER_NODE
   Check terminal conditions and repetition before using any TT result. */
void enterNode_step(unsigned int gsIndex, NegamaxNode* node)
  {
    unsigned int occurrences;
    float standPat;

    incrementNodeCtr();                                             //  Count every entered node, including TT hits.
    if(repetitionPathPrefixLength() > _REPETITION_PATH_PREFIX_CAPACITY || repetitionHistoryLength() > _REPETITION_HISTORY_CAPACITY)
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return;
      }

    memcpy(queryGameStateBuffer, node->gs, _GAMESTATE_BYTE_SIZE);
    copyQuery2EvalGSInput();

    //////////////////////////////////////////////////////////////////  Terminal test.
    if(isTerminal())
      {
        node->value = evaluate();                                   //  Exact side-to-move terminal score.
        if(!validScore(node->value))
          {
            inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
            return;
          }
                                                                    //  Terminal values are cheap to identify and evaluated before any TT probe.
        node->phase = (gsIndex == 0) ? _PHASE_COMPLETE : _PHASE_AFTER_CHILD;
        saveNode(node, gsIndex);
        return;
      }

    //////////////////////////////////////////////////////////////////  Repetition and context-qualified TT.
    repetitionState();
    copyEvalRepetitionOutput2AnswerRepetitionBuffer();
    saveRepetitionState(gsIndex);

    occurrences = repetitionOccurrenceCount(gsIndex);
    if(getStatus() != STATUS_RUNNING)
      return;
    if(historyVerdict((unsigned char)occurrences) == HISTORY_DRAW)
      {
        node->value = 0.0f;
        node->phase = (gsIndex == 0) ? _PHASE_COMPLETE : _PHASE_AFTER_CHILD;
        saveNode(node, gsIndex);
        return;                                                     //  Recompute draws instead of caching them.
      }
                                                                    //  Sum canonical keys so identical prior occurrences do not cancel.
                                                                    //  Makruk's countdown does not signal an irreversible move at zero.
                                                                    //  Retain the entire supplied history and hypothetical ancestry.
    const unsigned long long prior = (gsIndex == 0) ? rootHistoryContext : historyContextStack[gsIndex - 1];
    historyContextStack[gsIndex] = prior + repetitionKey(answerRepetitionStateBuffer);
    node->zhash = hash(node->gs);
    node->zhash ^= mixHistoryKey(prior ^ (node->depth > 0 ? SEARCH_HASH_SALT : QUIESCENCE_HASH_SALT));

    transpoProbe(gsIndex, node);
    if(getStatus() != STATUS_RUNNING || node->phase != _PHASE_ENTER_NODE)
      return;

    //////////////////////////////////////////////////////////////////  Check whether the side to move is in check.
    if(isSideToMoveInCheck())
      NN_SET_FLAG(node, NN_FLAG_IN_CHECK);
    else
      NN_CLEAR_FLAG(node, NN_FLAG_IN_CHECK);

    //////////////////////////////////////////////////////////////////  Leaf-node test.
    if(node->depth <= 0)
      {
                                                                    //  At the nominal cap, allow one last layer of mandatory evasions.
                                                                    //  The absolute cap still bounds perpetual chains of checks.
        if(node->depth <= -(signed char)_QUIESCENCE_HARD_LIMIT ||
           (node->depth <= -(signed char)_QUIESCENCE_MAX_PLY && !NN_HAS_FLAG(node, NN_FLAG_IN_CHECK)))
          {
            node->value = evaluate();                               //  Bounded horizon evaluation, not an option to pass.
            if(!validScore(node->value))
              {
                inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
                return;
              }
            node->phase = _PHASE_FINISH_NODE;
            saveNode(node, gsIndex);
            return;
          }

        if(!NN_HAS_FLAG(node, NN_FLAG_IN_CHECK))
          {
            standPat = evaluate();                                  //  Standing pat is permitted only outside check.
            if(!validScore(standPat))
              {
                inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
                return;
              }
            node->value = standPat;

            if(standPat >= node->beta)
              {
                node->phase = _PHASE_FINISH_NODE;                   //  Fail-soft lower bound.
                saveNode(node, gsIndex);
                return;
              }
            node->alpha = std::max(node->alpha, standPat);
          }
        else
          node->value = -std::numeric_limits<float>::infinity();    //  In check, search every legal evasion.

        node->phase = _PHASE_GEN_AND_ORDER;
        saveNode(node, gsIndex);
        return;
      }

                                                                    //  No null-move pruning: artificial passes are not trusted with
                                                                    //  Makruk's counting rules or zugzwang-prone endgames.
    node->phase = _PHASE_GEN_AND_ORDER;
    saveNode(node, gsIndex);
    return;
  }

/* A TT bound may cut off search, but must not change the original window.
   A cached root result must provide an exact value and a verified legal move. */
void transpoProbe(unsigned int gsIndex, NegamaxNode* node)
  {
    TranspoRecord ttRecord;
    unsigned int recordIndex, numMoves, i;
    bool exact, cutoff, legal;

    node->originalAlpha = node->alpha;
    statsIncrement(STATS_TT_PROBES_OFFSET);

    if(!probeTranspoRecord(hashIndex(node->zhash), node->zhash, &ttRecord, &recordIndex))
      return;

    statsIncrement(STATS_TT_HITS_OFFSET);
    if(!validScore(ttRecord.score))
      {
        invalidateTranspoRecord(recordIndex);
        return;
      }
    if(validMoveEncoding(ttRecord.bestMove))
      memcpy(node->ttHint, ttRecord.bestMove, _MOVE_BYTE_SIZE);

    if(ttRecord.depth < node->depth)
      return;
    statsIncrement(STATS_TT_DEPTH_QUALIFIED_OFFSET);

    exact = (ttRecord.type == NODE_TYPE_PV);
    cutoff = exact || (ttRecord.type == NODE_TYPE_CUT && ttRecord.score >= node->beta)
                   || (ttRecord.type == NODE_TYPE_ALL && ttRecord.score <= node->alpha);
    if(!cutoff)
      return;

    if(gsIndex == 0)
      {
        if(!exact)                                                  //  Root must return an exact result and a legal move.
          return;
        if(!validMoveEncoding(node->ttHint))
          {
            invalidateTranspoRecord(recordIndex);
            return;
          }
        copyQuery2EvalGSInput();                                    //  Re-establish this root in the planning module.
        numMoves = getMoves();
        if(numMoves == 0 || numMoves > _MAX_MOVES)
          {
            inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
            return;
          }
        copyEvalOutput2AnswerMovesBuffer(numMoves);
        legal = false;
        for(i = 0; i < numMoves; i++)
          if(memcmp(answerMovesBuffer + i * (_MOVE_BYTE_SIZE + 5), node->ttHint, _MOVE_BYTE_SIZE) == 0)
            {
              legal = true;                                         //  Both source and destination must match.
              break;
            }
        if(!legal)
          {
            node->ttHint[0] = _NONE;
            node->ttHint[1] = _NONE;
            invalidateTranspoRecord(recordIndex);
            return;
          }
      }

    statsIncrement(STATS_TT_CUTOFFS_OFFSET);
    node->value = ttRecord.score;
    if(exact)
      memcpy(node->bestMove, node->ttHint, _MOVE_BYTE_SIZE);
                                                                    //  No generated moves to release; no new TT entry to store.
    node->phase = (gsIndex == 0) ? _PHASE_COMPLETE : _PHASE_AFTER_CHILD;
    saveNode(node, gsIndex);
    return;
  }

/* HEARTBEAT NEGAMAX: _PHASE_GEN_AND_ORDER
   Generate the moves available from the given node and append them to the arena. */
void expansion_step(unsigned int gsIndex, NegamaxNode* node)
  {
    unsigned int negamaxMoveBufferLength;                           //  Size of the MOVE stack.
    unsigned int numMoves;

    NegamaxMove movesBuffer[_MAX_MOVES];                            //  Local storage to be filled, sorted, then appended to "negamaxMovesBuffer".
    signed int scores[_MAX_MOVES];                                  //  Scores furnished by both Evaluation Module (SEE, promotion, check)
                                                                    //  and by Negamax Module (TT best move, killer move, history heuristic).
    NegamaxMove move;
    long long score;

    unsigned char killerFlag;

    unsigned char buffer4[4];                                       //  Convert 4-byte arrays to their proper data types.
    signed int si4;
    unsigned char toMove;

    unsigned int outCount;
    bool isQ;
    bool inCheck;

    unsigned int i, j, answerBufferCtr;

    negamaxMoveBufferLength = restoreNegamaxMoveBufferLength();     //  Save the current length of the MOVE stack, before addition of moves.

    isQ = (node->depth <= 0);                                       //  Is the given node a quiescence-search extension?
    inCheck = NN_HAS_FLAG(node, NN_FLAG_IN_CHECK);                  //  Is the given node in check?

    for(i = 0; i < _GAMESTATE_BYTE_SIZE; i++)                       //  Copy "node"s "gs" to "queryGameStateBuffer" for getSortedMoves().
      queryGameStateBuffer[i] = node->gs[i];

    copyQuery2EvalGSInput();                                        //  Copy Negamax Module's "queryGameStateBuffer" to Evaluation Module's "inputBuffer".

    toMove = sideToMove();                                          //  (Ask the Evaluation Module) Which side is to move?
    numMoves = getMoves();                                          //  (Ask the Evaluation Module) Generate SEE-scored list of moves.
                                                                    //  (These are scored, quick-n-cheap, BUT NOT SORTED.)

                                                                    //  Only reset value/bestMove for NORMAL (not quiescence-extension) nodes.
    if(!isQ)                                                        //  In quiescence search, we already set node->value to standPat
      {                                                             //  (or -inf in check) in enterNode_step.
        node->value = -std::numeric_limits<float>::infinity();      //  Cause the first legal move to be the best found so far.
        node->bestMove[0] = _NONE;
        node->bestMove[1] = _NONE;
      }

    if(toMove > _BLACK_TO_MOVE || numMoves == 0 || numMoves > _MAX_MOVES || negamaxMoveBufferLength > _NEGAMAX_MOVE_ARENA_CAPACITY)
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return;
      }

    copyEvalOutput2AnswerMovesBuffer(numMoves);                     //  Copy from Evaluation Module's output buffer to Negamax Module's "answerMovesBuffer".

    answerBufferCtr = 0;                                            //  Convert each run of (_MOVE_BYTE_SIZE + 5) bytes in "answerMovesBuffer"
    outCount = 0;
    for(i = 0; i < numMoves; i++)                                   //  to a scored NegamaxMove for the moves arena.
      {
        for(j = 0; j < _MOVE_BYTE_SIZE; j++)                        //  Retrieve the bytes that define the move.
          move.moveByteArray[j] = answerMovesBuffer[answerBufferCtr++];

        for(j = 0; j < 4; j++)                                      //  Copy the 4 bytes of the move's SEE score from the global buffer.
          buffer4[j] = answerMovesBuffer[answerBufferCtr++];
        memcpy(&si4, buffer4, 4);                                   //  Force the 4-byte buffer into a SIGNED int.
        score = si4;                                                //  Save the rough, SEE score to a local array.

        move.quietMove = answerMovesBuffer[answerBufferCtr++];      //  0: quiet; 1: capture or promotion.

        if(!validMoveEncoding(move.moveByteArray) || move.quietMove > MOVEFLAG_NOISY)
          {
            inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
            return;
          }

        if(isQ && !inCheck)                                         //  Quiescence filtering:
          {                                                         //  - if in check: keep ALL legal moves (evasions)
                                                                    //  - else: keep only noisy moves (captures/promotions)
            if(move.quietMove == MOVEFLAG_QUIET)                    //  Quiet ==> Skip in quiescence search.
              continue;
          }
        if(!isQ && move.quietMove == MOVEFLAG_QUIET)                //  Killer/history (not applied to quiescence search.)
          {
            killerFlag = killerLookup(node->ply, move.moveByteArray);
            if(killerFlag == KILLER_FOUND_FIRST)
              score += MOVE_SORTING_KILLER_MOVE_1_BONUS;
            else if(killerFlag == KILLER_FOUND_SECOND)
              score += MOVE_SORTING_KILLER_MOVE_2_BONUS;
            score += historyLookup(toMove, move.moveByteArray);
          }

        movesBuffer[outCount] = move;                               //  Keep it.
        scores[outCount] = (signed int)std::max((long long)std::numeric_limits<signed int>::min(), std::min((long long)std::numeric_limits<signed int>::max(), score));
        outCount++;
      }

    node->moveOffset = negamaxMoveBufferLength;                     //  The offset into "negamaxMovesBuffer" of where this node's child-moves begin.
    node->moveCount = outCount;                                     //  Overwrite moveCount with the filtered count.
    node->moveNextPtr = 0;

    if(node->moveCount == 0)
      {
        if(!isQ || inCheck)                                         //  A nonterminal position requiring a move must have an evasion or legal move.
          {
            inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
            return;
          }
        node->phase = _PHASE_FINISH_NODE;                           //  Quiet quiescence node: retain stand-pat.
        saveNode(node, gsIndex);
        return;
      }

    quicksort(true, scores, movesBuffer, 0, node->moveCount - 1);
    for(i = 0; i < node->moveCount; i++)
      if(memcmp(movesBuffer[i].moveByteArray, node->ttHint, _MOVE_BYTE_SIZE) == 0)
        {
          move = movesBuffer[i];                                    //  Move the complete TT hint to the front, regardless of tactical score.
          for(j = i; j > 0; j--)
            movesBuffer[j] = movesBuffer[j - 1];
          movesBuffer[0] = move;
          break;
        }

    if(node->moveCount > _NEGAMAX_MOVE_ARENA_CAPACITY - negamaxMoveBufferLength)
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return;
      }

    for(i = 0; i < node->moveCount; i++)                            //  Write the sorted move-data to the global buffer.
      {
        saveMove(movesBuffer + i, negamaxMoveBufferLength);         //  Write the move-data at the (current) end of the "stack".
        negamaxMoveBufferLength++;                                  //  Increase the length of the "stack".
      }

    saveNegamaxMoveBufferLength(negamaxMoveBufferLength);           //  Write the new, expanded length of the "stack".

    node->phase = _PHASE_NEXT_MOVE;                                 //  On next pulse, take the next child.
    saveNode(node, gsIndex);                                        //  Save the newly expanded node.

    return;
  }

/* HEARTBEAT NEGAMAX: _PHASE_NEXT_MOVE
   Push the next move to be explored. */
void nextMove_step(unsigned int gsIndex, NegamaxNode* node)
  {
    unsigned int negamaxSearchBufferLength;                         //  Size of the NODE stack.
    unsigned int globalMoveIndex;                                   //  Compute the global offset of NegamaxMoves into "negamaxMovesBuffer".
    NegamaxNode child;
    NegamaxMove move;
    unsigned int i;

    negamaxSearchBufferLength = restoreNegamaxSearchBufferLength(); //  Save the current length of the NODE stack, before addition of a child node.

    if(node->moveNextPtr >= node->moveCount)                        //  If there are no more moves, then we're done generating children for this node.
      {                                                             //  ( >= rather than == is the "belt + suspenders" approach.)
        node->phase = _PHASE_FINISH_NODE;
        saveNode(node, gsIndex);
        return;                                                     //  End heartbeat.
      }

    if(node->depth <= -(signed char)_QUIESCENCE_HARD_LIMIT ||
       negamaxSearchBufferLength >= _NEGAMAX_NODE_STACK_CAPACITY ||
       node->moveOffset > restoreNegamaxMoveBufferLength() ||
       node->moveCount > restoreNegamaxMoveBufferLength() - node->moveOffset)
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return;
      }
    globalMoveIndex = node->moveOffset + node->moveNextPtr;         //  Index into "negamaxMovesBuffer".
    restoreMove(globalMoveIndex, &move);                            //  Recover the NegamaxMove struct from the global byte-array.

    node->moveNextPtr++;                                            //  Point to the next move.
    node->phase = _PHASE_AFTER_CHILD;                               //  Advance this node's phase.
    saveNode(node, gsIndex);                                        //  Write the updated node.

    for(i = 0; i < _GAMESTATE_BYTE_SIZE; i++)                       //  Copy "node"s "gs" to "queryGameStateBuffer" for makeMove().
      queryGameStateBuffer[i] = node->gs[i];
    copyQuery2EvalGSInput();                                        //  Copy Negamax Module's "queryGameStateBuffer" to Evaluation Module's "inputGameStateBuffer".

    for(i = 0; i < _MOVE_BYTE_SIZE; i++)                            //  Copy the byte-array of the move to be made to "queryMoveBuffer" for makeMove().
      queryMoveBuffer[i] = move.moveByteArray[i];
    copyQuery2EvalMoveInput();                                      //  Copy Negamax Module's "queryMoveBuffer" to Evaluation Module's "inputMoveBuffer".

    makeMove();                                                     //  (Ask the Evaluation Module) Apply the move to the game state.

    copyEvalOutput2AnswerGSBuffer();                                //  Copy Evaluation Module's "outputGameStateBuffer" to Negamax Module's "answerGameStateBuffer".

    for(i = 0; i < _GAMESTATE_BYTE_SIZE; i++)                       //  Copy "answerGameStateBuffer" to child's "gs".
      child.gs[i] = answerGameStateBuffer[i];

    child.parent = gsIndex;                                         //  Fill in the child node, descended from the given node.
    child.parentMove[0] = move.moveByteArray[0];                    //  Move the parent made to get here.
    child.parentMove[1] = move.moveByteArray[1];

    child.bestMove[0] = _NONE;                                      //  Blank.
    child.bestMove[1] = _NONE;

    child.moveOffset = 0;                                           //  Blank.
    child.moveCount = 0;
    child.moveNextPtr = 0;

    child.depth = (signed char)(node->depth - 1);                   //  Depth/ply bookkeeping.
    child.ply = (unsigned char)(node->ply + 1);

    child.originalAlpha = -node->beta;                              //  Negamax window flip.
    child.alpha = -node->beta;
    child.beta = -node->alpha;
    child.value = -std::numeric_limits<float>::infinity();

    child.zhash = 0L;
    child.ttHint[0] = _NONE;
    child.ttHint[1] = _NONE;

    child.phase = _PHASE_ENTER_NODE;                                //  Receive at this phase.
    child.flags = 0;

    saveNode(&child, negamaxSearchBufferLength);                    //  Encode this new node at the end of the stack.
    saveNegamaxSearchBufferLength(negamaxSearchBufferLength + 1);   //  Increment the length of the stack.

    return;                                                         //  End heartbeat.
  }

/* HEARTBEAT NEGAMAX: _PHASE_AFTER_CHILD
   Incorporate the node's data into its parent. */
void afterChild_step(unsigned int gsIndex, NegamaxNode* node)
  {
    NegamaxNode parent;
    unsigned int parentIndex;
    NegamaxMove move;
    unsigned int moveIndex;
    unsigned int negamaxSearchBufferLength;
    float score;
    unsigned int i;

    parentIndex = node->parent;                                     //  Parent must be the preceding node on the DFS stack.
    if(gsIndex == 0 || parentIndex != gsIndex - 1 || !validScore(node->value))
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return;
      }
    restoreNode(parentIndex, &parent);
    negamaxSearchBufferLength = restoreNegamaxSearchBufferLength();

    score = -node->value;

    if(parent.moveNextPtr == 0 || parent.moveNextPtr > parent.moveCount ||
       parent.moveOffset > restoreNegamaxMoveBufferLength() ||
       parent.moveCount > restoreNegamaxMoveBufferLength() - parent.moveOffset)
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return;
      }

    moveIndex = parent.moveOffset + parent.moveNextPtr - 1;
    restoreMove(moveIndex, &move);

    if(score > parent.value)
      {
        parent.value = score;
        for(i = 0; i < _MOVE_BYTE_SIZE; i++)
          parent.bestMove[i] = node->parentMove[i];
      }

    if(score > parent.alpha)                                        //  Update parent's alpha.
      parent.alpha = score;
    if(parent.alpha >= parent.beta)                                 //  Cutoff.
      {
        if(parent.depth > 0 && move.quietMove == MOVEFLAG_QUIET)
          {
            killerAdd(parent.ply, move.moveByteArray);
                                                                    //  Only consult the evaluator for the moving side on a cutoff.
            memcpy(queryGameStateBuffer, parent.gs, _GAMESTATE_BYTE_SIZE);
            copyQuery2EvalGSInput();
            const unsigned char toMove = sideToMove();
            if(toMove > _BLACK_TO_MOVE)
              {
                inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
                return;
              }
            historyUpdate(toMove, (unsigned char)parent.depth, move.moveByteArray);
          }

        parent.phase = _PHASE_FINISH_NODE;                          //  Parent's work is done.
      }
    else                                                            //  Not a cutoff.
      {
        if(parent.moveNextPtr >= parent.moveCount)
          parent.phase = _PHASE_FINISH_NODE;
        else
          parent.phase = _PHASE_NEXT_MOVE;
      }

    saveNode(&parent, parentIndex);                                 //  Save the parent.

    saveNegamaxSearchBufferLength(negamaxSearchBufferLength - 1);   //  Shorten the length of the node stack; effectively "popping" this node.

    return;
  }

/* HEARTBEAT NEGAMAX: _PHASE_FINISH_NODE
   Conditionally write to the Transpo Table and finish this node. */
void finishNode_step(unsigned int gsIndex, NegamaxNode* node)
  {
    TranspoRecord ttEntry;

    if(!validScore(node->value))
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return;
      }

    if(node->moveCount > 0)                                         //  Only if this node generated moves at all (rather than early exiting).
      {
        const unsigned int len = restoreNegamaxMoveBufferLength();
        if(node->moveOffset > len || node->moveCount != len - node->moveOffset)
          {
            inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
            return;
          }
        saveNegamaxMoveBufferLength(node->moveOffset);              //  Roll back the moves arena.
      }

    ttEntry.lock = node->zhash;
    memcpy(ttEntry.bestMove, node->bestMove, _MOVE_BYTE_SIZE);
    ttEntry.depth = node->depth;
    ttEntry.score = node->value;
    ttEntry.age = getGeneration();

    if(node->value <= node->originalAlpha)
      ttEntry.type = NODE_TYPE_ALL;
    else if(node->value >= node->beta)
      ttEntry.type = NODE_TYPE_CUT;
    else
      ttEntry.type = NODE_TYPE_PV;
    storeTranspoRecord(hashIndex(node->zhash), &ttEntry);

    if(node->parent == gsIndex)                                     //  Only the ROOT NODE has itself as its own parent.
      node->phase = _PHASE_COMPLETE;                                //  Prepare to write final output and report completion.
    else                                                            //  Else: set node phase to _PHASE_AFTER_CHILD so that this child updates its parent
      node->phase = _PHASE_AFTER_CHILD;                             //  and then pops itself.

    saveNode(node, gsIndex);
    return;
  }

/**************************************************************************************************
 Quicksort  */

void quicksort(bool desc, signed int* scores, NegamaxMove* moves, unsigned int lo, unsigned int hi)
  {
    unsigned int p;

    if(lo < hi)
      {
        p = partition(desc, scores, moves, lo, hi);

        if(p > 0)                                                   //  PREVENT ROLL-OVER TO 0xFFFF.
          quicksort(desc, scores, moves, lo, p - 1);                //  Left side: start quicksort.
        if(p < 65535)                                               //  PREVENT ROLL-OVER TO 0x0000.
          quicksort(desc, scores, moves, p + 1, hi);                //  Right side: start quicksort.
      }

    return;
  }

unsigned int partition(bool desc, signed int* scores, NegamaxMove* moves, unsigned int lo, unsigned int hi)
  {
    signed int pivot = scores[hi];
    unsigned int i = lo;
    unsigned int j;
    unsigned char k;
    signed int tmpSignedInt;
    NegamaxMove tmpMove;
    bool trigger;

    for(j = lo; j < hi; j++)
      {
        if(desc)
          trigger = (scores[j] > pivot);                            //  SORT DESCENDING.
        else
          trigger = (scores[j] < pivot);                            //  SORT ASCENDING.

        if(trigger)
          {
            tmpSignedInt = scores[i];                               //  Swap scores[i] with scores[j].
            scores[i]    = scores[j];
            scores[j]    = tmpSignedInt;

            for(k = 0; k < _MOVE_BYTE_SIZE; k++)                    //  tmp gets [i].
              tmpMove.moveByteArray[k] = moves[i].moveByteArray[k];
            tmpMove.quietMove = moves[i].quietMove;

            for(k = 0; k < _MOVE_BYTE_SIZE; k++)                    //  [i] gets [j].
              moves[i].moveByteArray[k] = moves[j].moveByteArray[k];
            moves[i].quietMove = moves[j].quietMove;

            for(k = 0; k < _MOVE_BYTE_SIZE; k++)                    //  [j] gets tmp.
              moves[j].moveByteArray[k] = tmpMove.moveByteArray[k];
            moves[j].quietMove = tmpMove.quietMove;

            i++;
          }
      }

    tmpSignedInt = scores[i];                                       //  Swap scores[i] with scores[hi].
    scores[i]    = scores[hi];
    scores[hi]   = tmpSignedInt;

    for(k = 0; k < _MOVE_BYTE_SIZE; k++)                            //  tmp gets [i].
      tmpMove.moveByteArray[k] = moves[i].moveByteArray[k];
    tmpMove.quietMove = moves[i].quietMove;

    for(k = 0; k < _MOVE_BYTE_SIZE; k++)                            //  [i] gets [hi].
      moves[i].moveByteArray[k] = moves[hi].moveByteArray[k];
    moves[i].quietMove = moves[hi].quietMove;

    for(k = 0; k < _MOVE_BYTE_SIZE; k++)                            //  [hi] gets tmp.
      moves[hi].moveByteArray[k] = tmpMove.moveByteArray[k];
    moves[hi].quietMove = tmpMove.quietMove;

    return i;
  }

/**************************************************************************************************
 Search-buffer functions  */

/* Read the first 4 bytes from "negamaxSearchBuffer" and return the unsigned int they describe. */
unsigned int restoreNegamaxSearchBufferLength(void)
  {
    unsigned char buffer4[4];
    unsigned int ui4;
    unsigned char i;

    for(i = 0; i < 4; i++)                                          //  Copy the first 4 bytes from the global buffer.
      buffer4[i] = negamaxSearchBuffer[i];
    memcpy(&ui4, buffer4, 4);                                       //  Force the 4-byte buffer into an unsigned int.
    return ui4;                                                     //  Return the unsigned int.
  }

/* Read the first 4 bytes from "negamaxMovesBuffer" and return the unsigned int they describe. */
unsigned int restoreNegamaxMoveBufferLength(void)
  {
    unsigned char buffer4[4];
    unsigned int ui4;
    unsigned char i;

    for(i = 0; i < 4; i++)                                          //  Copy the first 4 bytes from the global buffer.
      buffer4[i] = negamaxMovesBuffer[i];
    memcpy(&ui4, buffer4, 4);                                       //  Force the 4-byte buffer into an unsigned int.
    return ui4;                                                     //  Return the unsigned int.
  }

/* Write the given "len" to the first 4 bytes of "negamaxSearchBuffer". */
void saveNegamaxSearchBufferLength(unsigned int len)
  {
    unsigned char buffer4[4];
    unsigned char i;

    memcpy(buffer4, (unsigned char*)(&len), 4);                     //  Force unsigned int into 4-byte unsigned char buffer.
    for(i = 0; i < 4; i++)                                          //  Write 4-byte buffer to "negamaxSearchBuffer".
      negamaxSearchBuffer[i] = buffer4[i];

    return;
  }

/* Write the given "len" to the first 4 bytes of "negamaxMovesBuffer". */
void saveNegamaxMoveBufferLength(unsigned int len)
  {
    unsigned char buffer4[4];
    unsigned char i;

    memcpy(buffer4, (unsigned char*)(&len), 4);                     //  Force unsigned int into 4-byte unsigned char buffer.
    for(i = 0; i < 4; i++)                                          //  Write 4-byte buffer to "negamaxMovesBuffer".
      negamaxMovesBuffer[i] = buffer4[i];

    return;
  }

/* In "negamaxSearchBuffer", at an offset of "index" * sizeof(NegamaxNode), read the bytes there into the given struct, "node". */
void restoreNode(unsigned int index, NegamaxNode* node)
  {
    unsigned char buffer[_NEGAMAX_NODE_BYTE_SIZE];
    unsigned char buffer4[4];
    unsigned char buffer8[8];
    unsigned int ui4;
    float f4;
    unsigned long long ull8;

    unsigned int i, j;

    for(i = 0; i < _NEGAMAX_NODE_BYTE_SIZE; i++)                    //  Copy a slice of "negamaxSearchBuffer" to the local "buffer".
      buffer[i] = negamaxSearchBuffer[index * _NEGAMAX_NODE_BYTE_SIZE + 4 + i];

    i = 0;                                                          //  Reset "i" to iterate through local buffer.
    for(j = 0; j < _GAMESTATE_BYTE_SIZE; j++)                       //  Recover node's gamestate byte array from local buffer.
      node->gs[j] = buffer[i++];                                    //  NODE.GS

    for(j = 0; j < 4; j++)                                          //  Copy 4 bytes from the local buffer.
      buffer4[j] = buffer[i++];
    memcpy(&ui4, buffer4, 4);                                       //  Force the 4-byte buffer into an unsigned int.
    node->parent = ui4;                                             //  NODE.PARENT

    for(j = 0; j < _MOVE_BYTE_SIZE; j++)                            //  Recover node's parent-move from local buffer.
      node->parentMove[j] = buffer[i++];                            //  NODE.PARENTMOVE

    for(j = 0; j < _MOVE_BYTE_SIZE; j++)                            //  Recover node's best-move from local buffer.
      node->bestMove[j] = buffer[i++];                              //  NODE.BESTMOVE

    for(j = 0; j < 4; j++)                                          //  Copy 4 bytes from the local buffer.
      buffer4[j] = buffer[i++];
    memcpy(&ui4, buffer4, 4);                                       //  Force the 4-byte buffer into an unsigned int.
    node->moveOffset = ui4;                                         //  NODE.MOVEOFFSET

    for(j = 0; j < 4; j++)                                          //  Copy 4 bytes from the local buffer.
      buffer4[j] = buffer[i++];
    memcpy(&ui4, buffer4, 4);                                       //  Force the 4-byte buffer into an unsigned int.
    node->moveCount = ui4;                                          //  NODE.MOVECOUNT

    for(j = 0; j < 4; j++)                                          //  Copy 4 bytes from the local buffer.
      buffer4[j] = buffer[i++];
    memcpy(&ui4, buffer4, 4);                                       //  Force the 4-byte buffer into an unsigned int.
    node->moveNextPtr = ui4;                                        //  NODE.MOVENEXTPTR

    node->depth = (signed char)buffer[i++];                         //  NODE.DEPTH
    node->ply = (unsigned char)buffer[i++];                         //  NODE.PLY

    for(j = 0; j < 4; j++)                                          //  Copy 4 bytes from the local buffer.
      buffer4[j] = buffer[i++];
    memcpy(&f4, buffer4, 4);                                        //  Force the 4-byte buffer into a float.
    node->originalAlpha = f4;                                       //  NODE.ORIGINALALPHA

    for(j = 0; j < 4; j++)                                          //  Copy 4 bytes from the local buffer.
      buffer4[j] = buffer[i++];
    memcpy(&f4, buffer4, 4);                                        //  Force the 4-byte buffer into a float.
    node->alpha = f4;                                               //  NODE.ALPHA

    for(j = 0; j < 4; j++)                                          //  Copy 4 bytes from the local buffer.
      buffer4[j] = buffer[i++];
    memcpy(&f4, buffer4, 4);                                        //  Force the 4-byte buffer into a float.
    node->beta = f4;                                                //  NODE.BETA

    for(j = 0; j < 4; j++)                                          //  Copy 4 bytes from the local buffer.
      buffer4[j] = buffer[i++];
    memcpy(&f4, buffer4, 4);                                        //  Force the 4-byte buffer into a float.
    node->value = f4;                                               //  NODE.VALUE

    for(j = 0; j < 8; j++)                                          //  Copy 8 bytes from the local buffer.
      buffer8[j] = buffer[i++];
    memcpy(&ull8, buffer8, 8);                                      //  Force the 8-byte buffer into an unsigned long long.
    node->zhash = ull8;                                             //  NODE.ZHASH

    for(j = 0; j < _MOVE_BYTE_SIZE; j++)
      node->ttHint[j] = buffer[i++];                                //  NODE.TTHINT.
    i += 2;                                                         //  Two reserved bytes preserve the original node width.

    node->phase = buffer[i++];                                      //  NODE.PHASE
    node->flags = buffer[i++];                                      //  NODE.FLAGS

    return;
  }

/* Write bytes for the given struct "node" to "negamaxSearchBuffer" at an offset of "index" * sizeof(NegamaxNode). */
void saveNode(NegamaxNode* node, unsigned int index)
  {
    unsigned char buffer[_NEGAMAX_NODE_BYTE_SIZE];
    unsigned char buffer4[4];
    unsigned char buffer8[8];
    unsigned int ui4;
    float f4;
    unsigned long long ull8;

    unsigned int i, j;

    i = 0;
    for(j = 0; j < _GAMESTATE_BYTE_SIZE; j++)                       //  Copy node's gamestate byte array to buffer.
      buffer[i++] = node->gs[j];                                    //  NODE.GS

    ui4 = node->parent;                                             //  Copy node's parent index to buffer.
    memcpy(buffer4, (unsigned char*)(&ui4), 4);                     //  Force unsigned int into 4-byte unsigned char buffer.
    for(j = 0; j < 4; j++)                                          //  Append 4-byte buffer to buffer.
      buffer[i++] = buffer4[j];                                     //  NODE.PARENT

    for(j = 0; j < _MOVE_BYTE_SIZE; j++)                            //  Copy node's parent-move to buffer.
      buffer[i++] = node->parentMove[j];                            //  NODE.PARENTMOVE

    for(j = 0; j < _MOVE_BYTE_SIZE; j++)                            //  Copy node's best-move to buffer.
      buffer[i++] = node->bestMove[j];                              //  NODE.BESTMOVE

    ui4 = node->moveOffset;                                         //  Copy the node's move-offset to the buffer.
    memcpy(buffer4, (unsigned char*)(&ui4), 4);                     //  Force unsigned int into 4-byte unsigned char buffer.
    for(j = 0; j < 4; j++)                                          //  Append 4-byte buffer to buffer.
      buffer[i++] = buffer4[j];                                     //  NODE.MOVEOFFSET

    ui4 = node->moveCount;                                          //  Copy the node's move-count to the buffer.
    memcpy(buffer4, (unsigned char*)(&ui4), 4);                     //  Force unsigned int into 4-byte unsigned char buffer.
    for(j = 0; j < 4; j++)                                          //  Append 4-byte buffer to buffer.
      buffer[i++] = buffer4[j];                                     //  NODE.MOVECOUNT

    ui4 = node->moveNextPtr;                                        //  Copy the node's move-to-try-next to the buffer.
    memcpy(buffer4, (unsigned char*)(&ui4), 4);                     //  Force unsigned int into 4-byte unsigned char buffer.
    for(j = 0; j < 4; j++)                                          //  Append 4-byte buffer to buffer.
      buffer[i++] = buffer4[j];                                     //  NODE.MOVENEXTPTR

    buffer[i++] = (unsigned char)node->depth;                       //  NODE.DEPTH
    buffer[i++] = (unsigned char)node->ply;                         //  NODE.PLY

    f4 = node->originalAlpha;                                       //  Copy the node's originalAlpha to the buffer.
    memcpy(buffer4, (unsigned char*)(&f4), 4);                      //  Force float into 4-byte unsigned char buffer.
    for(j = 0; j < 4; j++)                                          //  Append 4-byte buffer to buffer.
      buffer[i++] = buffer4[j];                                     //  NODE.ORIGINALALPHA

    f4 = node->alpha;                                               //  Copy the node's alpha to the buffer.
    memcpy(buffer4, (unsigned char*)(&f4), 4);                      //  Force float into 4-byte unsigned char buffer.
    for(j = 0; j < 4; j++)                                          //  Append 4-byte buffer to buffer.
      buffer[i++] = buffer4[j];                                     //  NODE.ALPHA

    f4 = node->beta;                                                //  Copy the node's beta to the buffer.
    memcpy(buffer4, (unsigned char*)(&f4), 4);                      //  Force float into 4-byte unsigned char buffer.
    for(j = 0; j < 4; j++)                                          //  Append 4-byte buffer to buffer.
      buffer[i++] = buffer4[j];                                     //  NODE.BETA

    f4 = node->value;                                               //  Copy the node's value to the buffer.
    memcpy(buffer4, (unsigned char*)(&f4), 4);                      //  Force float into 4-byte unsigned char buffer.
    for(j = 0; j < 4; j++)                                          //  Append 4-byte buffer to buffer.
      buffer[i++] = buffer4[j];                                     //  NODE.VALUE

    ull8 = node->zhash;                                             //  Copy the node's zhash to the buffer.
    memcpy(buffer8, (unsigned char*)(&ull8), 8);                    //  Force unsigned long long into 8-byte unsigned char buffer.
    for(j = 0; j < 8; j++)                                          //  Append 8-byte buffer to buffer.
      buffer[i++] = buffer8[j];                                     //  NODE.ZHASH

    for(j = 0; j < _MOVE_BYTE_SIZE; j++)
      buffer[i++] = node->ttHint[j];                                //  NODE.TTHINT
    buffer[i++] = 0;                                                //  Two reserved bytes preserve the original node width.
    buffer[i++] = 0;

    buffer[i++] = node->phase;                                      //  NODE.PHASE
    buffer[i++] = node->flags;                                      //  NODE.FLAGS

    for(i = 0; i < _NEGAMAX_NODE_BYTE_SIZE; i++)                    //  Now write "buffer" to an offset location in "negamaxSearchBuffer".
      negamaxSearchBuffer[index * _NEGAMAX_NODE_BYTE_SIZE + 4 + i] = buffer[i];

    return;
  }

/* In "negamaxMovesBuffer", at an offset of "index" * sizeof(NegamaxMove), read the bytes there into the given struct, "moveData". */
void restoreMove(unsigned int index, NegamaxMove* moveData)
  {
    unsigned char buffer[_NEGAMAX_MOVE_BYTE_SIZE];
    unsigned int i, j;

    for(i = 0; i < _NEGAMAX_MOVE_BYTE_SIZE; i++)                    //  Copy a slice of "negamaxMovesBuffer" to the local "buffer".
      buffer[i] = negamaxMovesBuffer[4 + index * _NEGAMAX_MOVE_BYTE_SIZE + i];

    i = 0;
    for(j = 0; j < _MOVE_BYTE_SIZE; j++)
      moveData->moveByteArray[j] = buffer[i++];                     //  MOVE.MOVEBYTEARRAY

    moveData->quietMove = buffer[i++];                              //  MOVE.QUIETMOVE

    return;
  }

/* Write bytes for the given Negamax move (byte array) to "negamaxMovesBuffer" at an offset of "index" * _MOVE_BYTE_SIZE. */
void saveMove(NegamaxMove* moveData, unsigned int index)
  {
    unsigned char buffer[_NEGAMAX_MOVE_BYTE_SIZE];
    unsigned int i, j;

    i = 0;
    for(j = 0; j < _MOVE_BYTE_SIZE; j++)
      buffer[i++] = moveData->moveByteArray[j];                     //  MOVE.MOVEBYTEARRAY

    buffer[i++] = moveData->quietMove;                              //  MOVE.QUIETMOVE

    for(i = 0; i < _NEGAMAX_MOVE_BYTE_SIZE; i++)                    //  Now write "buffer" to an offset location in "negamaxMovesBuffer".
      negamaxMovesBuffer[4 + index * _NEGAMAX_MOVE_BYTE_SIZE + i] = buffer[i];

    return;
  }

/**************************************************************************************************
 Zobrist hashing  */

static inline unsigned long long zobristKey(unsigned int index)
  {
    unsigned long long key;                                         //  Copy 8 bytes from the serial buffer.
                                                                    //  Force the 8-byte buffer into an unsigned long long.
    memcpy(&key, &zobristHashBuffer[index * 8], sizeof(unsigned long long));
    return key;
  }

/* Game State Encoding:

   Byte [     0] = Side to move: [7][6][5][4][3][2][1][0]
                                  ^  ^  ^  ^  ^  ^  ^  ^
                                  |  |  |  |  |  |  |  +--- reserved
                                  |  |  |  |  |  |  +------ reserved
                                  |  |  |  |  |  +--------- reserved
                                  |  |  |  |  +------------ reserved
                                  |  |  |  +--------------- reserved
                                  |  |  +------------------ reserved
                                  |  +--------------------- reserved
                                  +------------------------ ON: white to move; OFF: black to move.
   Bytes[ 1, 64] = Board encoding.
   Byte [    65] = Makruk countdown.  */

/* Hash the given byte array "hashInputBuffer". */
unsigned long long hash(unsigned char* hashInputBuffer)
  {
    unsigned long long h = 0L;
    unsigned int index;
    unsigned char moveCtr;
    unsigned int i;

    if((hashInputBuffer[0] & 128) == 128)                           //  Hash the side to move.
      h ^= zobristKey(W_TO_MOVE);

    i = 1;
    for(index = 0; index < _NONE; index++)
      {
                                                                    //  There can be no pawns on rows 1, 2, 6, 7, or 8.
        if(hashInputBuffer[i] == _WHITE_PAWN && index >= 16 && index < 40)
          h ^= zobristKey(WP_A3 + index - 16);
        else if(hashInputBuffer[i] == _WHITE_KNIGHT)
          h ^= zobristKey(WN_A1 + index);
        else if(hashInputBuffer[i] == _WHITE_BISHOP)
          h ^= zobristKey(WB_A1 + index);
        else if(hashInputBuffer[i] == _WHITE_ROOK)
          h ^= zobristKey(WR_A1 + index);
        else if(hashInputBuffer[i] == _WHITE_QUEEN)
          h ^= zobristKey(WQ_A1 + index);
        else if(hashInputBuffer[i] == _WHITE_KING)
          h ^= zobristKey(WK_A1 + index);
                                                                    //  There can be no pawns on rows 1, 2, 3, 7, or 8.
        else if(hashInputBuffer[i] == _BLACK_PAWN && index >= 24 && index < 48)
          h ^= zobristKey(BP_A4 + index - 24);
        else if(hashInputBuffer[i] == _BLACK_KNIGHT)
          h ^= zobristKey(BN_A1 + index);
        else if(hashInputBuffer[i] == _BLACK_BISHOP)
          h ^= zobristKey(BB_A1 + index);
        else if(hashInputBuffer[i] == _BLACK_ROOK)
          h ^= zobristKey(BR_A1 + index);
        else if(hashInputBuffer[i] == _BLACK_QUEEN)
          h ^= zobristKey(BQ_A1 + index);
        else if(hashInputBuffer[i] == _BLACK_KING)
          h ^= zobristKey(BK_A1 + index);

        i++;
      }

    moveCtr = hashInputBuffer[i];                                   //  Hash the Makruk countdown.
    if(moveCtr > 128)
      moveCtr = 128;
    h ^= zobristKey(MOVE_CTR_0 + moveCtr);

    return h;
  }

/**************************************************************************************************
 Killer-move functions  */

/* Look up the given move, at the given ply.
   If this is the first (freshest) killer-move listed, then return 1.
   If this is the second (less fresh) killer-move listed, then return 2.
   If the given move, at the given ply is not found, return 0. */
unsigned char killerLookup(unsigned char ply, unsigned char* moveByteArray)
  {
    unsigned int offset;

    if(ply >= _KILLER_MOVE_MAX_DEPTH || !validMoveEncoding(moveByteArray))
      return KILLER_NOT_FOUND;
    offset = ply * _KILLER_MOVE_PER_PLY * 2;
    if(killerMovesTableBuffer[offset] == moveByteArray[0] && killerMovesTableBuffer[offset + 1] == moveByteArray[1])
      return KILLER_FOUND_FIRST;

    offset += 2;
    if(killerMovesTableBuffer[offset] == moveByteArray[0] && killerMovesTableBuffer[offset + 1] == moveByteArray[1])
      return KILLER_FOUND_SECOND;

    return KILLER_NOT_FOUND;
  }

/* Add the given killer move at the given ply.
   Demote whatever was there before. */
void killerAdd(unsigned char ply, unsigned char* moveByteArray)
  {
    unsigned int offset = ply * _KILLER_MOVE_PER_PLY * 2;
    unsigned char tmpFrom, tmpTo;
    if(ply >= _KILLER_MOVE_MAX_DEPTH || !validMoveEncoding(moveByteArray))
      return;
                                                                    //  If the given move is already equal to the first preferred killer,
                                                                    //  then do nothing.
    if(killerMovesTableBuffer[offset] == moveByteArray[0] && killerMovesTableBuffer[offset + 1] == moveByteArray[1])
      return;
                                                                    //  If the given move is already equal to the second preferred killer,
                                                                    //  then promote number 2 to number 1 and demote number 1 to number 2.
    if(killerMovesTableBuffer[offset + 2] == moveByteArray[0] && killerMovesTableBuffer[offset + 3] == moveByteArray[1])
      {
        tmpFrom = killerMovesTableBuffer[offset + 2];               //  Killer #2 --> tmp
        tmpTo   = killerMovesTableBuffer[offset + 3];
                                                                    //  Killer #1 --> Killer #2
        killerMovesTableBuffer[offset + 2] = killerMovesTableBuffer[offset    ];
        killerMovesTableBuffer[offset + 3] = killerMovesTableBuffer[offset + 1];

        killerMovesTableBuffer[offset    ] = tmpFrom;               //  tmp --> Killer #1
        killerMovesTableBuffer[offset + 1] = tmpTo;

        return;
      }
                                                                    //  If the given move is new,
                                                                    //  then drop number 2, demote number 1 to number 2, and the given move the new number 1.
    killerMovesTableBuffer[offset + 2] = killerMovesTableBuffer[offset    ];
    killerMovesTableBuffer[offset + 3] = killerMovesTableBuffer[offset + 1];

    killerMovesTableBuffer[offset    ] = moveByteArray[0];
    killerMovesTableBuffer[offset + 1] = moveByteArray[1];

    return;
  }

/**************************************************************************************************
 History-heuristic functions  */

/* Look up the history-heuristic score for the given side to move, the given move. */
unsigned int historyLookup(unsigned char sideToMove, unsigned char* moveByteArray)
  {
    if(sideToMove > _BLACK_TO_MOVE || !validMoveEncoding(moveByteArray))
      return 0;
    unsigned int offset = sideToMove * _NONE * _NONE + moveByteArray[0] * _NONE + moveByteArray[1];
    return (unsigned int)historyTableBuffer[offset];
  }

/* Increment the history-heuristic score for the given side to move, the given move (from/to). */
void historyUpdate(unsigned char sideToMove, unsigned char ply, unsigned char* moveByteArray)
  {
    unsigned int inc = ply * ply;
    unsigned int value;
    if(sideToMove > _BLACK_TO_MOVE || !validMoveEncoding(moveByteArray))
      return;
    unsigned int offset = sideToMove * _NONE * _NONE + moveByteArray[0] * _NONE + moveByteArray[1];
    value = historyTableBuffer[offset] + inc;

    historyTableBuffer[offset] = (value > 255) ? 255 : (unsigned char)value;

    return;
  }

/* Discount old ordering statistics at each new pondering schedule. */
void ageHistoryTable(void)
  {
    for(unsigned int i = 0; i < sizeof(historyTableBuffer); i++)
      historyTableBuffer[i] >>= 1;
  }

/**************************************************************************************************
 Node Ctr++  */

void incrementNodeCtr(void)
  {
    unsigned int ctr;
    unsigned char buffer4[4];
    unsigned char i;

    for(i = 0; i < 4; i++)
      buffer4[i] = inputParametersBuffer[PARAM_BUFFER_NODESSEARCHED_OFFSET + i];

    memcpy(&ctr, buffer4, 4);                                       //  Force the 4-byte buffer into an unsigned int.

    ctr++;

    memcpy(buffer4, (unsigned char*)(&ctr), 4);                     //  Force the unsigned int into a 4-byte temp buffer.
    for(i = 0; i < 4; i++)                                          //  Copy bytes to parameters buffer.
      inputParametersBuffer[PARAM_BUFFER_NODESSEARCHED_OFFSET + i] = buffer4[i];

    return;
  }

/**************************************************************************************************
 Transposition-table functions.  */

/* Increase the generation stamp in the transposition table.
   Call this function from JavaScript when a new set of possible opponent moves is generated.
   When the transpo-table counter rolls over, we dump the entire table.
   The bool returned here simply indicates to JavaScript when that happens (we might like to know). */
void incTranspoTableGeneration(void)
  {
    incGeneration();
    return;
  }

unsigned int statsGet(unsigned int offset)
  {
    unsigned int value;
    memcpy(&value, statsBuffer + offset, 4);
    return value;
  }

void statsSet(unsigned int offset, unsigned int value)
  {
    memcpy(statsBuffer + offset, &value, 4);
    return;
  }

void statsIncrement(unsigned int offset)
  {
    unsigned int value = statsGet(offset);
    statsSet(offset, value + 1);
    return;
  }

void resetTTStats(void)
  {
    memset(statsBuffer, 0, _STATS_BUFFER_SIZE);
    return;
  }

unsigned int getTTProbes(void)
  {
    return statsGet(STATS_TT_PROBES_OFFSET);
  }

unsigned int getTTHits(void)
  {
    return statsGet(STATS_TT_HITS_OFFSET);
  }

unsigned int getTTDepthQualified(void)
  {
    return statsGet(STATS_TT_DEPTH_QUALIFIED_OFFSET);
  }

unsigned int getTTCutoffs(void)
  {
    return statsGet(STATS_TT_CUTOFFS_OFFSET);
  }

/**************************************************************************************************
 Repetition History Functions.  */

/* Avalanche an unsigned 64-bit value (arithmetic wraps intentionally). */
static unsigned long long mixHistoryKey(unsigned long long value)
  {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
  }

/* Hash canonical repetition bytes; independent of the Zobrist key layout.
   These keys qualify cached search scores, never adjudicate a draw. */
static unsigned long long repetitionKey(const unsigned char* position)
  {
    unsigned long long h = 14695981039346656037ULL;
    for(unsigned int i = 0; i < _REPETITION_STATE_BYTE_SIZE; i++)
      {
        h ^= position[i];
        h *= 1099511628211ULL;
      }
    return mixHistoryKey(h);
  }

static bool prepareHistoryContext(void)
  {
    const unsigned int historyLen = repetitionHistoryLength();
    const unsigned int prefixLen = repetitionPathPrefixLength();
    if(historyLen > _REPETITION_HISTORY_CAPACITY || prefixLen > _REPETITION_PATH_PREFIX_CAPACITY)
      return false;

    rootHistoryContext = 0;
    for(unsigned int i = 0; i < historyLen; i++)
      rootHistoryContext += repetitionKey(repetitionHistoryBuffer + 4 + i * _REPETITION_STATE_BYTE_SIZE);
    for(unsigned int i = 0; i < prefixLen; i++)
      rootHistoryContext += repetitionKey(repetitionPathBuffer + _REPETITION_PATH_HEADER_SIZE + i * _REPETITION_STATE_BYTE_SIZE);
    return true;
  }

unsigned char repetitionPathPrefixLength(void)
  {
    return repetitionPathBuffer[0];
  }

unsigned int repetitionPathNodeOffset(unsigned int gsIndex)
  {
    return _REPETITION_PATH_HEADER_SIZE + (repetitionPathBuffer[0] + gsIndex) * _REPETITION_STATE_BYTE_SIZE;
  }

void saveRepetitionState(unsigned int gsIndex)
  {
    memcpy(&repetitionPathBuffer[ repetitionPathNodeOffset(gsIndex) ], answerRepetitionStateBuffer, _REPETITION_STATE_BYTE_SIZE);
    return;
  }

unsigned int repetitionOccurrenceCount(unsigned int gsIndex)
  {
    unsigned int count = 0;
    unsigned int historyLen;
    unsigned int prefixLen;
    unsigned int livePathLen;
    unsigned int i;

    unsigned char* target;
    unsigned char* candidate;
                                                                    //  Guard before computing a pointer.
    if(gsIndex >= _NEGAMAX_NODE_STACK_CAPACITY || repetitionPathPrefixLength() > _REPETITION_PATH_PREFIX_CAPACITY)
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return 0;
      }
                                                                    //  The canonical state belonging to this node.
    target = &repetitionPathBuffer[ repetitionPathNodeOffset(gsIndex) ];

    //////////////////////////////////////////////////////////////////  Search the REAL game history.
    historyLen = repetitionHistoryLength();
    if(historyLen > _REPETITION_HISTORY_CAPACITY)                   //  This should never happen: signal an error.
      {
        inputParametersBuffer[PARAM_BUFFER_STATUS_OFFSET] = STATUS_ERROR;
        return 0;
      }

    for(i = 0; i < historyLen; i++)
      {
        candidate = &repetitionHistoryBuffer[4 + i * _REPETITION_STATE_BYTE_SIZE];
        if(memcmp(target, candidate, _REPETITION_STATE_BYTE_SIZE) == 0)
          count++;
      }

    //////////////////////////////////////////////////////////////////  Search the LIVE hypothetical path.
    prefixLen = repetitionPathPrefixLength();
    livePathLen = prefixLen + gsIndex + 1;                          //  Includes the current node itself.

    for(i = 0; i < livePathLen; i++)
      {
        candidate = &repetitionPathBuffer[_REPETITION_PATH_HEADER_SIZE + i * _REPETITION_STATE_BYTE_SIZE];
        if(memcmp(target, candidate, _REPETITION_STATE_BYTE_SIZE) == 0)
          count++;
      }

    return count;
  }

unsigned int repetitionHistoryLength(void)
  {
    unsigned int len;
    memcpy(&len, &repetitionHistoryBuffer[0], 4);
    return len;
  }