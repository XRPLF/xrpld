#pragma once

#include <xrpl/basics/contract.h>

#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace xrpl::test {

/**
 * Create a directory and remove it when done.
 *
 * The guard removes the directory only if it created the directory, and only
 * if the directory is empty. A problem found during removal goes to std::cerr.
 */
class DirGuard
{
protected:
    using Path = std::filesystem::path;

private:
    Path subDir_;
    bool rmSubDir_{false};

protected:
    /**
     * Remove a directory if it is an empty directory, else report it.
     *
     * @param toRm Directory to remove.
     */
    static void
    rmDir(Path const& toRm)
    {
        if (is_directory(toRm) && is_empty(toRm))
        {
            remove(toRm);
        }
        else
        {
            std::cerr << "Expected " << toRm.string() << " to be an empty existing directory.\n";
        }
    }

public:
    /**
     * Remove the directory if the guard created it.
     */
    ~DirGuard()
    {
        try
        {
            if (rmSubDir_)
                rmDir(subDir_);
        }
        catch (std::exception const& e)
        {
            // A destructor must not throw, so report the error and go on.
            std::cerr << "Error in ~DirGuard: " << e.what() << '\n';
        }
    }

    /**
     * Create the directory if it does not exist yet.
     *
     * @param subDir Directory to create, relative to the working directory or
     * absolute.
     * @param useCounter Append a number that is unique in this process to the
     * directory name.
     *
     * @throws std::runtime_error if a file, not a directory, already has the
     * resulting name.
     */
    explicit DirGuard(Path subDir, bool useCounter = true) : subDir_(std::move(subDir))
    {
        using namespace std::filesystem;

        static auto kSubDirCounter = 0;
        if (useCounter)
            subDir_ += std::to_string(++kSubDirCounter);
        if (!exists(subDir_))
        {
            create_directory(subDir_);
            rmSubDir_ = true;
        }
        else if (!is_directory(subDir_))
        {
            // Cannot run the test. Someone created a file where we want to
            // put our directory.
            Throw<std::runtime_error>("Cannot create directory: " + subDir_.string());
        }
    }

    DirGuard(DirGuard const&) = delete;
    DirGuard&
    operator=(DirGuard const&) = delete;

    /**
     * Get the directory.
     *
     * @return Path of the directory, including the counter if one was added.
     */
    [[nodiscard]] Path const&
    subdir() const
    {
        return subDir_;
    }
};

}  // namespace xrpl::test
