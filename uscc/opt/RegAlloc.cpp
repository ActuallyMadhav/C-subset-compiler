//
//  RegAlloc.cpp
//  uscc
//
//  Implements a register allocator based on the
//  RegAllocBasic allocator from LLVM.
//---------------------------------------------------------
//  Portions of the code in this file are:
//  Copyright (c) 2003-2014 University of Illinois at
//  Urbana-Champaign.
//  All rights reserved.
//
//  Distributed under the University of Illinois Open Source
//  License.
//---------------------------------------------------------
//  Remaining code is:
//---------------------------------------------------------
//  Copyright (c) 2014, Sanjay Madhav
//  All rights reserved.
//
//  This file is distributed under the BSD license.
//  See LICENSE.TXT for details.
//---------------------------------------------------------

#include "llvm/CodeGen/Passes.h"
#include "llvm_private/AllocationOrder.h"
#include "llvm_private/RegAllocBase.h"
#include "llvm/CodeGen/LiveDebugVariables.h"
#include "llvm/CodeGen/Spiller.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/CodeGen/CalcSpillWeights.h"
#include "llvm/CodeGen/LiveIntervals.h"
#include "llvm/CodeGen/LiveRangeEdit.h"
#include "llvm/CodeGen/LiveRegMatrix.h"
#include "llvm/CodeGen/LiveStacks.h"
#include "llvm/CodeGen/MachineBlockFrequencyInfo.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/RegAllocRegistry.h"
#include "llvm/CodeGen/SlotIndexes.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/VirtRegMap.h"
#include "llvm/IR/PassManager.h"
#include "llvm/InitializePasses.h"
#include "llvm/PassRegistry.h"
#include <cstddef>
#undef DEBUG
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include <cstdlib>
#include <queue>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <iostream>
#include <algorithm>

using namespace llvm;

#define DEBUG_TYPE "regalloc"

static FunctionPass* createUSCCRegisterAllocator();

static RegisterRegAlloc usccRegAlloc("uscc", "USCC register allocator",
									  createUSCCRegisterAllocator);

size_t NUM_COLORS = 4;

namespace {
	struct CompSpillWeight {
		bool operator()(const LiveInterval *A, const LiveInterval *B) const {
			return A->weight() < B->weight();
		}
	};
}

namespace {
	// PA7: Add any global members if you need

	/// RAUSCC allocator pass
	class RAUSCC : public MachineFunctionPass, public RegAllocBase {
		// context
		MachineFunction *MF;

		// PA7: Add any member variables if you need
		std::unordered_map<const LiveInterval *, std::unordered_set<const LiveInterval *>> interferenceGraph;
		std::vector<const LiveInterval *> liveIntervals;
        std::vector<const LiveInterval *> stack;
        bool spillOccurred = true;

		// state
		std::unique_ptr<Spiller> SpillerInstance;

		// Scratch space.  Allocated here to avoid repeated malloc calls in
		// selectOrSplit().
		BitVector UsableRegs;

		public:
		RAUSCC();

		/// Return the pass name.
		StringRef getPassName() const override {
		  return "Basic Register Allocator";
		}

		/// RAUSCC analysis usage.
		void getAnalysisUsage(AnalysisUsage &AU) const override;

		void releaseMemory() override;

		Spiller &spiller() override { return *SpillerInstance; }

        void enqueueImpl(const LiveInterval *LI) override {
	        // PA7: Implement
			stack.push_back(LI);	// push to back of stack
        }

        const LiveInterval *dequeue() override {
	        // PA7: Implement
			size_t size = stack.size();
			if(size){
				auto back = stack[size-1];	// pop_back() returns void so we need to read and store the val before popping to return
				stack.pop_back();
				return back;
			}			
          return nullptr;
        }

        MCRegister selectOrSplit(const LiveInterval &VirtReg,
                           SmallVectorImpl<Register> &SplitVRegs) override {
          llvm::llvm_unreachable_internal("This function is not used in RAUSCC!");
          return MCRegister();
        }


		/// Perform register allocation.
		bool runOnMachineFunction(MachineFunction &mf) override;

		// Helper for spilling all live virtual registers currently unified under preg
		// that interfere with the most recently queried lvr.  Return true if spilling
		// was successful, and append any new spilled/split intervals to splitLVRs.
		bool spillInterferences(const LiveInterval &VirtReg, MCRegister PhysReg,
							  SmallVectorImpl<Register> &SplitVRegs);

		void initGraph();
		void simplifyGraph();

		// helper function
		void removalHelper(const LiveInterval* node);

        unsigned allocation();
		static char ID;
	};

	char RAUSCC::ID = 0;

} // end anonymous namespace

RAUSCC::RAUSCC(): MachineFunctionPass(ID) {
	initializeLiveDebugVariablesWrapperLegacyPass(*PassRegistry::getPassRegistry());
	initializeLiveIntervalsWrapperPassPass(*PassRegistry::getPassRegistry());
	initializeSlotIndexesWrapperPassPass(*PassRegistry::getPassRegistry());
	initializeRegisterCoalescerLegacyPass(*PassRegistry::getPassRegistry());
	initializeMachineSchedulerLegacyPass(*PassRegistry::getPassRegistry());
	initializeLiveStacksWrapperLegacyPass(*PassRegistry::getPassRegistry());
	initializeMachineDominatorTreeWrapperPassPass(*PassRegistry::getPassRegistry());
	initializeMachineLoopInfoWrapperPassPass(*PassRegistry::getPassRegistry());
	initializeVirtRegMapWrapperLegacyPass(*PassRegistry::getPassRegistry());
	initializeLiveRegMatrixWrapperLegacyPass(*PassRegistry::getPassRegistry());
}

void RAUSCC::getAnalysisUsage(AnalysisUsage &AU) const {
	AU.setPreservesCFG();
	AU.addRequired<AAResultsWrapperPass>();
	AU.addPreserved<AAResultsWrapperPass>();
	AU.addRequired<LiveIntervalsWrapperPass>();
	AU.addPreserved<LiveIntervalsWrapperPass>();
	AU.addPreserved<SlotIndexesWrapperPass>();
	AU.addRequired<LiveDebugVariablesWrapperLegacy>();
	AU.addPreserved<LiveDebugVariablesWrapperLegacy>();
	AU.addRequired<LiveStacksWrapperLegacy>();
	AU.addPreserved<LiveStacksWrapperLegacy>();
	AU.addRequired<MachineBlockFrequencyInfoWrapperPass>();
	AU.addPreserved<MachineBlockFrequencyInfoWrapperPass>();
	AU.addRequired<MachineDominatorTreeWrapperPass>();
	AU.addPreserved<MachineDominatorTreeWrapperPass>();
	AU.addRequired<MachineLoopInfoWrapperPass>();
	AU.addPreserved<MachineLoopInfoWrapperPass>();
	AU.addRequired<VirtRegMapWrapperLegacy>();
	AU.addPreserved<VirtRegMapWrapperLegacy>();
	AU.addRequired<LiveRegMatrixWrapperLegacy>();
	AU.addPreserved<LiveRegMatrixWrapperLegacy>();
	MachineFunctionPass::getAnalysisUsage(AU);
}

void RAUSCC::releaseMemory() {
	SpillerInstance.reset();
	liveIntervals.clear();
    interferenceGraph.clear();
    stack.clear();
}


// Spill or split all live virtual registers currently unified under PhysReg
// that interfere with VirtReg. The newly spilled or split live intervals are
// returned by appending them to SplitVRegs.
bool RAUSCC::spillInterferences(const LiveInterval &VirtReg, MCRegister PhysReg,
								 SmallVectorImpl<Register> &SplitVRegs) {
	// Record each interference and determine if all are spillable before mutating
	// either the union or live intervals.
	SmallVector<const LiveInterval*, 8> Intfs;

	// Collect interferences assigned to any alias of the physical register.
	for (MCRegUnit Unit : TRI->regunits(PhysReg)) {
		LiveIntervalUnion::Query &Q = Matrix->query(VirtReg, Unit);
		for (const LiveInterval *Intf : reverse(Q.interferingVRegs())) {
			if (!Intf->isSpillable() || Intf->weight() > VirtReg.weight())
				return false;
			Intfs.push_back(Intf);
		}
	}
	LLVM_DEBUG(dbgs() << "spilling " << TRI->getName(PhysReg) <<
		  " interferences with " << VirtReg << "\n");
	assert(!Intfs.empty() && "expected interference");
	llvm::errs() << "Spilling "; llvm::errs().flush(); VirtReg.dump();
	// Spill each interfering vreg allocated to PhysReg or an alias.
	for (unsigned i = 0, e = Intfs.size(); i != e; ++i) {
		const LiveInterval &Spill = *Intfs[i];

		// Skip duplicates.
		if (!VRM->hasPhys(Spill.reg()))
			continue;

		// Deallocate the interfering vreg by removing it from the union.
		// A LiveInterval instance may not be in a union during modification!
		Matrix->unassign(Spill);

		// Spill the extracted interval.
		LiveRangeEdit LRE(&Spill, SplitVRegs, *MF, *LIS, VRM);
		spiller().spill(LRE);
	}
	return true;
}

bool RAUSCC::runOnMachineFunction(MachineFunction &mf) {
	LLVM_DEBUG(dbgs() << "********** USCC REGISTER ALLOCATION **********\n"
		  << "********** Function: "
		  << mf.getName() << '\n');
	llvm::errs() << "********** USCC REGISTER ALLOCATION **********\n";
	std::string funcName(mf.getName());
	llvm::errs() << "********** Function: " << funcName << '\n';
	llvm::errs() << "NUM_COLORS=" << NUM_COLORS << '\n';
	MF = &mf;
	RegAllocBase::init(getAnalysis<VirtRegMapWrapperLegacy>().getVRM(),
					   getAnalysis<LiveIntervalsWrapperPass>().getLIS(),
					   getAnalysis<LiveRegMatrixWrapperLegacy>().getLRM());

    RegClassInfo.runOnMachineFunction(mf);

	MachineLoopInfo &MLI = getAnalysis<MachineLoopInfoWrapperPass>().getLI();
	MachineBlockFrequencyInfo &MBFI =
		getAnalysis<MachineBlockFrequencyInfoWrapperPass>().getMBFI();
	LiveStacks &LSS = getAnalysis<LiveStacksWrapperLegacy>().getLS();
	MachineDominatorTree &MDT =
		getAnalysis<MachineDominatorTreeWrapperPass>().getDomTree();

	VirtRegAuxInfo VRAI(*MF, *LIS, *VRM, MLI, MBFI);
	VRAI.calculateSpillWeightsAndHints();

	Spiller::RequiredAnalyses SpillerAnalyses{*LIS, LSS, MDT, MBFI};
	SpillerInstance.reset(
		createInlineSpiller(SpillerAnalyses, *MF, *VRM, VRAI, Matrix));

	// PA7: Implement

	//initGraph();
	// for(size_t i = 0; i < liveIntervals.size(); i++){
	// 	llvm::errs() << interferenceGraph[liveIntervals[i]].size() << '\n';
	// 	liveIntervals[i]->dump();
	// }

	spillOccurred = true;
	
	while(spillOccurred){
		spillOccurred = false;

		for (unsigned i = 0, e = MRI->getNumVirtRegs(); i != e; ++i) {
			// reg ID
			Register Reg = Register::index2VirtReg(i);
			// if is not a DEBUG register
			if (MRI->reg_nodbg_empty(Reg))
				continue;
			if (VRM->hasPhys(Reg)) {
				// Remove it from the Interference Matrix;
				// this also clears its mapping in VirtRegMap
				Matrix->unassign(LIS->getInterval(Reg));
			}
		}

		initGraph();
		simplifyGraph();
		allocation();
	}

	// Diagnostic output before rewriting
	LLVM_DEBUG(dbgs() << "Post alloc VirtRegMap:\n" << *VRM << "\n");

	releaseMemory();
	return true;
}

// Build an interference graph
void RAUSCC::initGraph() {
	// PA7: Implement

	// first clear all 3 containers
	interferenceGraph.clear();
	liveIntervals.clear();
	stack.clear();

	// copied from pa7 pdf
	// change the index into a register
	for (unsigned i = 0, e = MRI->getNumVirtRegs(); i != e; ++i) {
		// reg ID
		Register Reg = Register::index2VirtReg(i);
		// if is not a DEBUG register
		if (MRI->reg_nodbg_empty(Reg))
			continue;
		// get the respective LiveInterval
		const LiveInterval *VirtReg = &LIS->getInterval(Reg);

		liveIntervals.push_back(VirtReg);	// add to liveIntervals

		interferenceGraph.insert({VirtReg, {}});	// insert as a key into interferenceGraph
	}

	for(size_t i = 0; i < liveIntervals.size(); i++){
		for(size_t j = i + 1; j < liveIntervals.size(); j++){
			const LiveInterval* interval_i = liveIntervals[i];
			const LiveInterval* interval_j = liveIntervals[j];

			if(interval_i->overlaps(*interval_j)){
				// create an edge in the graph that goes in both directions
				interferenceGraph[interval_i].insert(interval_j);
				interferenceGraph[interval_j].insert(interval_i);
			}
		}
	}
}

void RAUSCC::simplifyGraph()
{
	// PA7: Implement
	while(!interferenceGraph.empty()){
		bool rescanFlag = false;

		for(size_t i = 0; i < liveIntervals.size(); i++){
			if(!interferenceGraph.count(liveIntervals[i])){
				continue;
			}
			if(interferenceGraph[liveIntervals[i]].size() < NUM_COLORS){
				size_t numOfNeighbors = interferenceGraph[liveIntervals[i]].size();

				llvm::errs() << "Found neighbors=" << numOfNeighbors << " for ";
				liveIntervals[i]->dump();
				llvm::errs() << "Removal: ";
				liveIntervals[i]->dump();

				removalHelper(liveIntervals[i]);
				enqueue(liveIntervals[i]);

				rescanFlag = true;
				
				break;
			}
		}

		if(!rescanFlag){
			const LiveInterval* best = nullptr;

			for(size_t i = 0; i < liveIntervals.size(); i++){
				if(!interferenceGraph.count(liveIntervals[i])){
					continue;
				}
				if(best == nullptr || liveIntervals[i]->weight() < best->weight()){
					best = liveIntervals[i];
				}
			}
			size_t numOfNeighbors = interferenceGraph[best].size();
			llvm::errs() << "Spill candidate (neighbors=" << numOfNeighbors << ") pushed optimistically: ";
			best->dump();
			llvm::errs() << "Note: This node would have been spilled in Chaitin, " << "but is pushed to stack optimistically.\n";
			enqueue(best);
			removalHelper(best);
			llvm::errs() << "Removal: ";
			best->dump();
		}
	}
}

// helper function to remove erase neighbour's set and then its own oentry
void RAUSCC::removalHelper(const LiveInterval* node){
	auto& neighbourSet = interferenceGraph[node];

	for(auto& neighbour : neighbourSet){
		interferenceGraph[neighbour].erase(node);
	}

	interferenceGraph.erase(node);
}

unsigned RAUSCC::allocation() {
  // Assign virtual registers to available physical registers.
  while (const LiveInterval *virtReg = dequeue()) {
    Matrix->invalidateVirtRegs();

    SmallVector<Register, 4> splitVRegs;

    // Check for an available register in this class.
    // NOTE: This line crashes if RegClassInfo is not initialized in runOnMachineFunction!
    AllocationOrder Order =
        AllocationOrder::create(virtReg->reg(), *VRM, RegClassInfo, Matrix);
    MCRegister availablePhysReg;

	for (MCPhysReg PhysReg : Order) {
      // Check for interference in PhysReg
      if (Matrix->checkInterference(*virtReg, PhysReg) == LiveRegMatrix::IK_Free) {
        // PhysReg is available, allocate it.
        availablePhysReg = MCRegister(PhysReg);
        errs() << "Assigning to physical register " <<
               TRI->getName(availablePhysReg) << ": " << *virtReg << "\n";
        break;
      }
	}

    if (availablePhysReg) {
        Matrix->assign(*virtReg, availablePhysReg);
    } else {
        // Step #3: Chaitin-Briggs algorithm
        // If some vertex cannot be colored, then pick an uncolored vertex to spill
        llvm::errs() << "Misspeculation in Chaitin-Briggs: spill happens for ";
        llvm::errs().flush();
        virtReg->dump();
        llvm::errs() << "Spilling "; 
        llvm::errs().flush(); 
        virtReg->dump();

        if (!virtReg->isSpillable())
            return ~0u;

        LiveRangeEdit LRE(virtReg, splitVRegs, *MF, *LIS, VRM);
        spiller().spill(LRE);

        for (auto reg : splitVRegs) {
          const LiveInterval *splitVirtReg = &LIS->getInterval(reg);
          assert(!VRM->hasPhys(splitVirtReg->reg()) && "Register already assigned");
          if (MRI->reg_nodbg_empty(reg)) {
            LIS->removeInterval(splitVirtReg->reg());
            continue;
          }
          errs() << "add new interval for spilling to the IG: " << *splitVirtReg << "\n";
          assert(splitVirtReg->reg().isVirtual() &&
              "expect split value in virtual register");
        }
        // Step #3: Chaitin-Briggs algorithm
        // If we spill, we must stop allocation and restart the main loop
        spillOccurred = true;
        break;
    }
  }
  return 0;
}

FunctionPass* createUSCCRegisterAllocator() {
	return new RAUSCC();
}
