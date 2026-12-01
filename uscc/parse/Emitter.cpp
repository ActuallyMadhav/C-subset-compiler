//
//  Emitter.cpp
//  uscc
//
//  Implements helper classes related to LLVM IR
//  construction.
//
//---------------------------------------------------------
//  Copyright (c) 2014, Sanjay Madhav
//  All rights reserved.
//
//  This file is distributed under the BSD license.
//  See LICENSE.TXT for details.
//---------------------------------------------------------


#include "Emitter.h"
#include "Parse.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wconversion"
#include <llvm/IR/Value.h>
#include <llvm/IR/IRPrintingPasses.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/Bitcode/BitcodeWriterPass.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Analysis/LoopPass.h>
#include <llvm/Support/FormattedStream.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/ToolOutputFile.h>
#include <llvm/Analysis/TargetLibraryInfo.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/TargetParser/SubtargetFeature.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IRReader/IRReader.h>
#include "../opt/Passes.h"
#pragma clang diagnostic pop

#include <system_error>

using namespace uscc::parse;
using namespace llvm;

extern size_t NUM_COLORS;

CodeContext::CodeContext(StringTable& strings)
: mOwnedContext(std::make_unique<llvm::LLVMContext>())
, mGlobal(*mOwnedContext)
, mModule(nullptr)
, mBlock(nullptr)
, mStrings(strings)
, mPrintfIdent(nullptr)
, mZero(nullptr)
, mFunc(nullptr)
, mBreakBlocks()
, mContinueBlocks()
{

}

Emitter::Emitter(Parser& parser) noexcept
: mContext(parser.mStrings)
{
	if (parser.mNeedPrintf)
	{
		mContext.mPrintfIdent = parser.mSymbols.getIdentifier("printf");
	}

	// Initialize zero
	mContext.mZero = Constant::getNullValue(IntegerType::getInt32Ty(mContext.mGlobal));

	// This is what kicks off the generation of the LLVM IR from the AST
	parser.mRoot->emitIR(mContext);
}

void Emitter::optimize() noexcept
{
	legacy::PassManager pm;
	uscc::opt::registerOptPasses(pm);
	pm.run(*mContext.mModule);
}

void Emitter::print() noexcept
{
	legacy::PassManager pm;
	pm.add(createPrintModulePass(outs()));
	pm.run(*mContext.mModule);
}

void Emitter::writeBitcode(const char* fileName) noexcept
{
	legacy::PassManager pm;
	std::error_code ec;
	raw_fd_ostream file(fileName, ec, sys::fs::OF_None);
	if (ec)
	{
		errs() << "uscc: error opening " << fileName << ": " << ec.message() << "\n";
		return;
	}
	pm.add(createBitcodeWriterPass(file));
	pm.run(*mContext.mModule);
}

bool Emitter::verify() noexcept
{
	return !verifyModule(*mContext.mModule);
}

// This function will take the bitcode emitted by uscc and convert it to assembly
bool Emitter::writeAsm(const char *fileName, unsigned long numColors) noexcept
{
	NUM_COLORS = static_cast<size_t>(numColors);
	Module* mod = mContext.mModule;

	InitializeNativeTarget();
	InitializeNativeTargetAsmPrinter();
	InitializeNativeTargetAsmParser();

	static bool sParsedOptions = false;
	if (!sParsedOptions)
	{
		const char* argv[] = {
			"uscc",
			"-optimize-regalloc=true",
			"-regalloc=uscc"
		};
		cl::ParseCommandLineOptions(3, argv, "uscc system compiler\n");
		sParsedOptions = true;
	}

	Triple TheTriple(sys::getDefaultTargetTriple());

	std::string Error;
	const Target* TheTarget = TargetRegistry::lookupTarget(TheTriple, Error);
	if (!TheTarget)
	{
		errs() << fileName << ": " << Error;
		return false;
	}

	std::string MCPU(sys::getHostCPUName());

	TargetOptions Options;
	Options.MCOptions.AsmVerbose = true;

	std::unique_ptr<TargetMachine> target(
		TheTarget->createTargetMachine(TheTriple, MCPU, "", Options,
									   std::optional<Reloc::Model>(),
									   std::optional<CodeModel::Model>(),
									   CodeGenOptLevel::Less));
	if (!target)
	{
		errs() << fileName << ": could not allocate target machine\n";
		return false;
	}

	std::error_code ec;
	raw_fd_ostream dest(fileName, ec, sys::fs::OF_Text);
	if (ec)
	{
		errs() << "uscc: error opening " << fileName << ": " << ec.message() << "\n";
		return false;
	}

	legacy::PassManager pm;
	pm.add(new TargetLibraryInfoWrapperPass(TheTriple));
	mod->setDataLayout(target->createDataLayout());

	if (target->addPassesToEmitFile(pm, dest, nullptr,
									CodeGenFileType::AssemblyFile))
	{
		errs() << fileName << ": target does not support generation of this"
			   << " file type!\n";
		return false;
	}

	pm.run(*mod);
	dest.flush();

	return true;
}
